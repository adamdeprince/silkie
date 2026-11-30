/*
 * cocoa_window.m
 * Copyright (C) 2017 Kovid Goyal <kovid at kovidgoyal.net>
 *
 * Distributed under terms of the GPL3 license.
 */


#include "state.h"
#include "cleanup.h"
#include "cocoa_window.h"
#include "native_ui.h"
#include "crypto.h"
#include "keys.h"
#include <Availability.h>
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#include <UserNotifications/UserNotifications.h>
#import <AudioToolbox/AudioServices.h>
#include <Security/Security.h>

#include <AvailabilityMacros.h>
// Needed for _NSGetProgname
#include <crt_externs.h>
#include <libproc.h>
#include <sys/param.h>
#include <objc/runtime.h>

static inline void
cleanup_cfrelease(void *__p) {
    CFTypeRef *tp = (CFTypeRef *)__p;
    CFTypeRef cf = *tp;
    if (cf) { CFRelease(cf); }
}
#define RAII_CoreFoundation(type, name, initializer) __attribute__((cleanup(cleanup_cfrelease))) type name = initializer

#if (MAC_OS_X_VERSION_MAX_ALLOWED < 101300)
#define NSControlStateValueOn NSOnState
#define NSControlStateValueOff NSOffState
#define NSControlStateValueMixed NSMixedState
#endif
#if (MAC_OS_X_VERSION_MAX_ALLOWED < 101200)
#define NSWindowStyleMaskResizable NSResizableWindowMask
#define NSEventModifierFlagOption NSAlternateKeyMask
#define NSEventModifierFlagCommand NSCommandKeyMask
#define NSEventModifierFlagControl NSControlKeyMask
#endif
#if (MAC_OS_X_VERSION_MAX_ALLOWED < 110000)
#define UNNotificationPresentationOptionList (1 << 3)
#define UNNotificationPresentationOptionBanner (1 << 4)
#endif

typedef int CGSConnectionID;
typedef int CGSWindowID;
typedef int CGSWorkspaceID;
typedef enum _CGSSpaceSelector { kCGSSpaceCurrent = 5, kCGSSpaceAll = 7 } CGSSpaceSelector;
extern CGSConnectionID _CGSDefaultConnection(void);
CFArrayRef CGSCopySpacesForWindows(CGSConnectionID Connection, CGSSpaceSelector Type, CFArrayRef Windows);

static NSMenuItem *title_menu = NULL;
static NSMenuItem *secure_input_title_menu = NULL;


static NSString *
find_app_name(void) {
    size_t i;
    NSDictionary *infoDictionary = [[NSBundle mainBundle] infoDictionary];

    // Keys to search for as potential application names
    NSString *name_keys[] = {
        @"CFBundleDisplayName",
        @"CFBundleName",
        @"CFBundleExecutable",
    };

    for (i = 0; i < sizeof(name_keys) / sizeof(name_keys[0]); i++) {
        id name = infoDictionary[name_keys[i]];
        if (name && [name isKindOfClass:[NSString class]] && ![name isEqualToString:@""]) { return name; }
    }

    char **progname = _NSGetProgname();
    if (progname && *progname) return @(*progname);

    // Really shouldn't get here
    return @"Silkie";
}

#define debug_key(...)                \
    if (OPT(debug_keyboard)) {        \
        fprintf(stderr, __VA_ARGS__); \
        fflush(stderr);               \
    }

// SecureKeyboardEntryController {{{
@interface SecureKeyboardEntryController : NSObject

@property(nonatomic, readonly) BOOL isDesired;
@property(nonatomic, readonly, getter=isEnabled) BOOL enabled;

+ (instancetype)sharedInstance;

- (void)toggle;
- (void)update;

@end

@implementation SecureKeyboardEntryController {
    int _count;
    BOOL _desired;
}

+ (instancetype)sharedInstance {
    static id instance;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{ instance = [[self alloc] init]; });
    return instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _desired = false;

        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(applicationDidResignActive:)
                                                     name:NSApplicationDidResignActiveNotification
                                                   object:nil];
        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(applicationDidBecomeActive:)
                                                     name:NSApplicationDidBecomeActiveNotification
                                                   object:nil];
        if ([NSApp isActive]) { [self update]; }
    }
    return self;
}

#pragma mark - API

- (void)toggle {
    // Set _desired to the opposite of the current state.
    _desired = !_desired;
    debug_key("SecureKeyboardEntry: toggle called. Setting desired to %d ", _desired);

    // Try to set the system's state of secure input to the desired state.
    [self update];
}

- (BOOL)isEnabled {
    return !!IsSecureEventInputEnabled();
}

- (BOOL)isDesired {
    return _desired;
}

#pragma mark - Notifications

- (void)applicationDidResignActive:(NSNotification *)notification {
    (void)notification;
    if (_count > 0) {
        debug_key("SecureKeyboardEntry: Application resigning active.");
        [self update];
    }
}

- (void)applicationDidBecomeActive:(NSNotification *)notification {
    (void)notification;
    if (self.isDesired) {
        debug_key("SecureKeyboardEntry: Application became active.");
        [self update];
    }
}

#pragma mark - Private

- (BOOL)allowed {
    return [NSApp isActive];
}

- (void)update {
    debug_key("Update secure keyboard entry. desired=%d active=%d\n", (int)self.isDesired, (int)[NSApp isActive]);
    const BOOL secure = self.isDesired && [self allowed];

    if (secure && _count > 0) {
        debug_key("Want to turn on secure input but it's already on\n");
        return;
    }

    if (!secure && _count == 0) {
        debug_key("Want to turn off secure input but it's already off\n");
        return;
    }

    debug_key("Before: IsSecureEventInputEnabled returns %d ", (int)self.isEnabled);
    if (secure) {
        OSErr err = EnableSecureEventInput();
        debug_key("EnableSecureEventInput err=%d ", (int)err);
        if (err) {
            debug_key("EnableSecureEventInput failed with error %d ", (int)err);
        } else {
            _count += 1;
        }
    } else {
        OSErr err = DisableSecureEventInput();
        debug_key("DisableSecureEventInput err=%d ", (int)err);
        if (err) {
            debug_key("DisableSecureEventInput failed with error %d ", (int)err);
        } else {
            _count -= 1;
        }
    }
    debug_key("After: IsSecureEventInputEnabled returns %d\n", (int)self.isEnabled);
}

@end
// }}}

static void
update_secure_input_menu_bar_indicator(BOOL enabled) {
    if (enabled) {
        if (secure_input_title_menu == NULL) {
            NSMenu *bar = [NSApp mainMenu];
            secure_input_title_menu = [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""];
            NSMenu *m = [[NSMenu alloc] initWithTitle:@"[Secure input]"];
            [secure_input_title_menu setSubmenu:m];
            [m release];
        }
    } else {
        if (secure_input_title_menu != NULL) {
            NSMenu *bar = [NSApp mainMenu];
            [bar removeItem:secure_input_title_menu];
            secure_input_title_menu = NULL;
        }
    }
}

@interface UserMenuItem : NSMenuItem
@property(nonatomic) size_t action_index;
@end

@implementation UserMenuItem {
}
@end

static bool application_command(NSString *name, bool perform);

@interface GlobalMenu : NSMenu <NSMenuDelegate>
@property(nonatomic, assign) NSMenuItem *cutItem;
@property(nonatomic, assign) NSMenuItem *selectAllItem;
@property(nonatomic, retain) NSMutableArray<NSMenuItem *> *applicationItems;
@end

@implementation GlobalMenu
- (void)dealloc {
    [_applicationItems release];
    [super dealloc];
}

- (void)updateEditShortcuts {
    // AppKit can claim disabled key equivalents. An edit command only owns its key while it has a responder.
    self.cutItem.keyEquivalent = [NSApp targetForAction:@selector(cut:) to:nil from:self.cutItem] ? @"x" : @"";
    self.selectAllItem.keyEquivalent = [NSApp targetForAction:@selector(selectAll:) to:nil from:self.selectAllItem] ? @"a" : @"";
    for (NSMenuItem *item in self.applicationItems) {
        NSArray<NSString *> *command = item.representedObject;
        NSString *key = application_command(command[0], false) ? command[1] : @"";
        if (![item.keyEquivalent isEqualToString:key]) item.keyEquivalent = key;
    }
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    (void)menu;
    [self updateEditShortcuts];
}

- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) [self updateEditShortcuts];
    return [super performKeyEquivalent:event];
}
@end


@interface GlobalMenuTarget : NSObject <NSMenuDelegate>
+ (GlobalMenuTarget *)shared_instance;
- (void)toggle_keyboard_focus:(NSMenuItem *)item;
- (void)run_application_command:(NSMenuItem *)item;
@end

typedef struct {
    NSMenu *menu;
    GlobalMenuTarget *menu_target;
    uint64_t pane;
    NSInteger index;
} KeyboardFocusMenu;

static void
add_keyboard_focus_item(uint64_t participant, uint64_t target, void *context) {
    KeyboardFocusMenu *focus = context;
    NSString *title = [NSString stringWithFormat:@"Keyboard %llu Focus", (unsigned long long)participant];
    NSMenuItem *item = [focus->menu insertItemWithTitle:title action:@selector(toggle_keyboard_focus:) keyEquivalent:@"" atIndex:focus->index++];
    item.target = focus->menu_target;
    item.representedObject = @[@(participant), @(focus->pane)];
    item.state = target == focus->pane ? NSControlStateValueOn : NSControlStateValueOff;
}

#define PENDING(selector, which)               \
    -(void)selector : (id)sender {             \
        (void)sender;                          \
        set_cocoa_pending_action(which, NULL); \
    }

@implementation GlobalMenuTarget

- (void)user_menu_action:(id)sender {
    UserMenuItem *m = sender;
    if (m.action_index < OPT(global_menu).count && OPT(global_menu.entries)) {
        set_cocoa_pending_action(USER_MENU_ACTION, OPT(global_menu).entries[m.action_index].definition);
    }
}

PENDING(edit_config_file, PREFERENCES_WINDOW)
PENDING(open_settings, OPEN_SETTINGS)
PENDING(new_os_window, NEW_OS_WINDOW)
PENDING(detach_tab, DETACH_TAB)
PENDING(close_os_window, CLOSE_OS_WINDOW)
PENDING(close_tab, CLOSE_TAB)
PENDING(new_tab, NEW_TAB)
PENDING(next_tab, NEXT_TAB)
PENDING(previous_tab, PREVIOUS_TAB)
PENDING(close_window, CLOSE_WINDOW)
PENDING(kill_window, KILL_WINDOW)
PENDING(reset_terminal, RESET_TERMINAL)
PENDING(clear_terminal_and_scrollback, CLEAR_TERMINAL_AND_SCROLLBACK)
PENDING(clear_scrollback, CLEAR_SCROLLBACK)
PENDING(clear_screen, CLEAR_SCREEN)
PENDING(clear_last_command, CLEAR_LAST_COMMAND)
PENDING(reload_config, RELOAD_CONFIG)
PENDING(toggle_macos_secure_keyboard_entry, TOGGLE_MACOS_SECURE_KEYBOARD_ENTRY)
PENDING(macos_cycle_through_os_windows, MACOS_CYCLE_THROUGH_OS_WINDOWS)
PENDING(macos_cycle_through_os_windows_backwards, MACOS_CYCLE_THROUGH_OS_WINDOWS_BACKWARDS)
PENDING(search_scrollback, SEARCH_SCROLLBACK)
PENDING(toggle_fullscreen, TOGGLE_FULLSCREEN)
PENDING(open_kitty_website, OPEN_KITTY_WEBSITE)
PENDING(hide_macos_app, HIDE)
PENDING(hide_macos_other_apps, HIDE_OTHERS)
PENDING(minimize_macos_window, MINIMIZE)
PENDING(quit, QUIT)
// A text field over the terminal, such as the find bar, edits its own text
static NSText *
field_with_keyboard(void) {
    NSResponder *r = [NSApp keyWindow].firstResponder;
    return [r isKindOfClass:[NSText class]] ? (NSText *)r : nil;
}

static bool
application_command(NSString *name, bool perform) {
    NSWindow *key_window = [NSApp keyWindow];
    if (!key_window) return false;
    NSText *field = field_with_keyboard();
    if (field) {
        const bool undo = [name isEqualToString:@"undo"], redo = [name isEqualToString:@"redo"];
        if (!undo && !redo) return false;
        NSUndoManager *manager = field.undoManager;
        if (!(undo ? manager.canUndo : manager.canRedo)) return false;
        if (perform) {
            if (undo) [manager undo];
            else [manager redo];
        }
        return true;
    }
    if (key_window.firstResponder != key_window.contentView) return false;
    const OSWindow *window = current_os_window();
    if (!window || !window->handle || !glfwGetCocoaWindow ||
        (NSWindow *)glfwGetCocoaWindow(window->handle) != key_window) return false;
    return screen_application_action(screen_for_active_pane(window), name.UTF8String, perform);
}

- (void)run_application_command:(NSMenuItem *)item {
    NSArray<NSString *> *command = item.representedObject;
    application_command(command[0], true);
}

- (void)paste_from_clipboard:(id)sender {
    NSText *t = field_with_keyboard();
    if (t) [t paste:sender];
    else set_cocoa_pending_action(PASTE_FROM_CLIPBOARD, NULL);
}

- (void)copy_or_noop:(id)sender {
    NSText *t = field_with_keyboard();
    if (t) [t copy:sender];
    else set_cocoa_pending_action(COPY_OR_NOOP, NULL);
}

#define USER_ACTION(selector)                                     \
    -(void)selector : (id)sender {                                \
        (void)sender;                                             \
        set_cocoa_pending_action(USER_MENU_ACTION, #selector);    \
    }
USER_ACTION(split_pane_horizontally)
USER_ACTION(split_pane_vertically)
USER_ACTION(toggle_pair_programming)
USER_ACTION(assign_keyboard_to_pane)
#undef USER_ACTION

#define FIND_ACTION(selector, name)                                                      \
    -(void)selector : (id)sender {                                                       \
        (void)sender;                                                                    \
        if (!application_command(name, true)) set_cocoa_pending_action(USER_MENU_ACTION, #selector); \
    }
FIND_ACTION(find, @"find")
FIND_ACTION(find_next, @"find-next")
FIND_ACTION(find_previous, @"find-previous")
FIND_ACTION(find_selection, @"find-selection")
#undef FIND_ACTION

- (void)toggle_input_trial:(id)sender {
    (void)sender;
    if (glfwCocoaToggleInputTrial) glfwCocoaToggleInputTrial();
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    for (NSInteger i = menu.numberOfItems; i > 0; i--) {
        if ([menu itemAtIndex:i - 1].action == @selector(toggle_keyboard_focus:)) [menu removeItemAtIndex:i - 1];
    }
    if (!glfwCocoaPairProgrammingEnabled || !glfwCocoaPairProgrammingEnabled() ||
        !glfwCocoaVisitKeyboardFocus || !glfwCocoaToggleKeyboardFocus) return;

    NSWindow *key_window = [NSApp keyWindow];
    const OSWindow *osw = current_os_window();
    if (!key_window || !osw || !osw->handle || !glfwGetCocoaWindow ||
        (NSWindow *)glfwGetCocoaWindow(osw->handle) != key_window || osw->active_tab >= osw->num_tabs) return;
    const Tab *tab = osw->tabs + osw->active_tab;
    if (tab->active_window >= tab->num_windows) return;
    const Window *pane = tab->windows + tab->active_window;
    if (!pane->visible || !pane->render_data.screen) return;

    const NSInteger assign_index = [menu indexOfItemWithTarget:self andAction:@selector(assign_keyboard_to_pane:)];
    if (assign_index < 0) return;
    KeyboardFocusMenu focus = {.menu = menu, .menu_target = self, .pane = pane->id, .index = assign_index + 1};
    glfwCocoaVisitKeyboardFocus(add_keyboard_focus_item, &focus);
}

- (void)toggle_keyboard_focus:(NSMenuItem *)item {
    NSArray<NSNumber *> *focus = item.representedObject;
    const uint64_t pane = focus[1].unsignedLongLongValue;
    if (window_for_window_id(pane) && glfwCocoaToggleKeyboardFocus) {
        glfwCocoaToggleKeyboardFocus(focus[0].unsignedLongLongValue, pane);
    }
}

- (void)show_about_panel:(id)sender {
    (void)sender;
    NSString *url = @"https://silkie.goblinreactor.com/";
    NSMutableParagraphStyle *centered = [[[NSParagraphStyle defaultParagraphStyle] mutableCopy] autorelease];
    centered.alignment = NSTextAlignmentCenter;
    NSAttributedString *credits = [[[NSAttributedString alloc] initWithString:url attributes:@{
        NSLinkAttributeName: [NSURL URLWithString:url],
        NSFontAttributeName: [NSFont systemFontOfSize:[NSFont smallSystemFontSize]],
        NSParagraphStyleAttributeName: centered,
    }] autorelease];
    [NSApp orderFrontStandardAboutPanelWithOptions:@{NSAboutPanelOptionCredits: credits}];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action == @selector(run_application_command:)) {
        NSArray<NSString *> *command = item.representedObject;
        return application_command(command[0], false);
    } else if (item.action == @selector(toggle_macos_secure_keyboard_entry:)) {
        item.state = [SecureKeyboardEntryController sharedInstance].isDesired ? NSControlStateValueOn : NSControlStateValueOff;
    } else if (item.action == @selector(toggle_pair_programming:)) {
        if (!glfwCocoaPairProgrammingEnabled || !glfwCocoaSetPairProgrammingEnabled) return NO;
        item.state = glfwCocoaPairProgrammingEnabled() ? NSControlStateValueOn : NSControlStateValueOff;
    } else if (item.action == @selector(assign_keyboard_to_pane:)) {
        return glfwCocoaPairProgrammingEnabled && glfwCocoaPairProgrammingEnabled() && [NSApp keyWindow];
    } else if (item.action == @selector(toggle_input_trial:)) {
        return glfwCocoaToggleInputTrial && glfwCocoaPairProgrammingEnabled && glfwCocoaPairProgrammingEnabled();
    } else if (item.action == @selector(toggle_fullscreen:)) {
        item.title = ([NSApp currentSystemPresentationOptions] & NSApplicationPresentationFullScreen) ? @"Exit Full Screen" : @"Enter Full Screen";
        if (![NSApp keyWindow]) return NO;
    } else if (item.action == @selector(minimize_macos_window:)) {
        NSWindow *window = [NSApp keyWindow];
        if (!window || window.miniaturized || [NSApp currentSystemPresentationOptions] & NSApplicationPresentationFullScreen) return NO;
    } else if (
        item.action == @selector(close_os_window:) || item.action == @selector(close_tab:) || item.action == @selector(close_window:) || item.action == @selector(kill_window:) ||
        item.action == @selector(reset_terminal:) || item.action == @selector(clear_terminal_and_scrollback:) ||
        item.action == @selector(clear_last_command:) || item.action == @selector(clear_scrollback:) || item.action == @selector(clear_screen:) ||
        item.action == @selector(previous_tab:) || item.action == @selector(next_tab:) || item.action == @selector(detach_tab:) ||
        item.action == @selector(split_pane_horizontally:) || item.action == @selector(split_pane_vertically:)) {
        if (![NSApp keyWindow]) return NO;
    } else if (item.action == @selector(paste_from_clipboard:)) {
        if (![NSApp keyWindow]) return NO;
        if (field_with_keyboard()) return YES;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (![pb stringForType:NSPasteboardTypeString]) return NO;
    } else if (item.action == @selector(copy_or_noop:)) {
        if (![NSApp keyWindow]) return NO;
        if (field_with_keyboard()) return field_with_keyboard().selectedRange.length > 0;
        OSWindow *osw = current_os_window();
        if (osw && osw->num_tabs > osw->active_tab) {
            Tab *tab = osw->tabs + osw->active_tab;
            if (tab->num_windows > tab->active_window) {
                Screen *screen = tab->windows[tab->active_window].render_data.screen;
                if (screen && (screen->application_selection || screen_has_selection(screen))) return YES;
            }
        }
        return NO;
    }
    return YES;
}

#undef PENDING

+ (GlobalMenuTarget *)shared_instance {
    static GlobalMenuTarget *sharedGlobalMenuTarget = nil;
    @synchronized(self) {
        if (!sharedGlobalMenuTarget) {
            sharedGlobalMenuTarget = [[GlobalMenuTarget alloc] init];
            SecureKeyboardEntryController *k = [SecureKeyboardEntryController sharedInstance];
            if (!k.isDesired && [[NSUserDefaults standardUserDefaults] boolForKey:@"SecureKeyboardEntry"]) [k toggle];
            update_secure_input_menu_bar_indicator(k.isDesired);
        }
        return sharedGlobalMenuTarget;
    }
}

@end

typedef struct {
    char key[32];
    NSEventModifierFlags mods;
} GlobalShortcut;
typedef struct {
    GlobalShortcut new_os_window, close_os_window, close_tab, edit_config_file, open_settings, reload_config;
    GlobalShortcut previous_tab, next_tab, new_tab, split_pane_horizontally, split_pane_vertically, close_window, kill_window, reset_terminal;
    GlobalShortcut clear_terminal_and_scrollback, clear_screen, clear_scrollback, clear_last_command;
    GlobalShortcut toggle_macos_secure_keyboard_entry, toggle_fullscreen, open_kitty_website;
    GlobalShortcut hide_macos_app, hide_macos_other_apps, minimize_macos_window, quit, search_scrollback;
    GlobalShortcut macos_cycle_through_os_windows, macos_cycle_through_os_windows_backwards;
    GlobalShortcut paste_from_clipboard, copy_or_noop;
    GlobalShortcut find, find_next, find_previous, find_selection;
} GlobalShortcuts;
static GlobalShortcuts global_shortcuts;

static PyObject *
cocoa_set_global_shortcut(PyObject *self UNUSED, PyObject *args) {
    int mods;
    unsigned int key;
    const char *name;
    if (!PyArg_ParseTuple(args, "siI", &name, &mods, &key)) return NULL;
    GlobalShortcut *gs = NULL;
#define Q(x) \
    if (strcmp(name, #x) == 0) gs = &global_shortcuts.x
    Q(new_os_window);
    else Q(close_os_window); else Q(close_tab);
    else Q(edit_config_file); else Q(open_settings); else Q(new_tab);
    else Q(next_tab); else Q(previous_tab);
    else Q(split_pane_horizontally); else Q(split_pane_vertically); else Q(close_window); else Q(kill_window);
    else Q(reset_terminal); else Q(clear_terminal_and_scrollback);
    else Q(clear_scrollback); else Q(clear_screen);
    else Q(clear_last_command); else Q(reload_config);
    else Q(toggle_macos_secure_keyboard_entry); else Q(toggle_fullscreen);
    else Q(open_kitty_website); else Q(hide_macos_app);
    else Q(hide_macos_other_apps); else Q(minimize_macos_window);
    else Q(quit); else Q(search_scrollback);
    else Q(macos_cycle_through_os_windows); else Q(macos_cycle_through_os_windows_backwards);
    else Q(paste_from_clipboard); else Q(copy_or_noop);
    else Q(find); else Q(find_next); else Q(find_previous); else Q(find_selection);
#undef Q
    if (gs == NULL) {
        PyErr_SetString(PyExc_KeyError, "Unknown shortcut name");
        return NULL;
    }
    int cocoa_mods;
    get_cocoa_key_equivalent(key, mods, gs->key, 32, &cocoa_mods);
    gs->mods = cocoa_mods;
    if (gs->key[0]) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

// Implementation of applicationDockMenu: for the app delegate
static NSMenu *dockMenu = nil;
static NSMenu *
get_dock_menu(id self UNUSED, SEL _cmd UNUSED, NSApplication *sender UNUSED) {
    if (!dockMenu) {
        GlobalMenuTarget *global_menu_target = [GlobalMenuTarget shared_instance];
        dockMenu = [[NSMenu alloc] init];
        [[dockMenu addItemWithTitle:@"New Window" action:@selector(new_os_window:) keyEquivalent:@""] setTarget:global_menu_target];
    }
    return dockMenu;
}

static PyObject *notification_activated_callback = NULL;
static monotonic_t last_notification_response_at = 0;
static struct { pid_t pid; monotonic_t at; } last_other_instance_activation = {0};

static PyObject *
set_notification_activated_callback(PyObject *self UNUSED, PyObject *callback) {
    Py_CLEAR(notification_activated_callback);
    if (callback != Py_None) notification_activated_callback = Py_NewRef(callback);
    Py_RETURN_NONE;
}

static void
do_notification_callback(const char *identifier, const char *event, const char *action_identifer) {
    if (notification_activated_callback) {
        PyObject *ret =
            PyObject_CallFunction(notification_activated_callback, "sss", event, identifier ? identifier : "", action_identifer ? action_identifer : "");
        if (ret) Py_DECREF(ret);
        else PyErr_Print();
    }
}


@interface NotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation NotificationDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    (void)(center);
    (void)notification;
    UNNotificationPresentationOptions options = UNNotificationPresentationOptionSound;
    if (@available(macOS 11.0, *)) options |= UNNotificationPresentationOptionList | UNNotificationPresentationOptionBanner;
    else options |= (1 << 2); // UNNotificationPresentationOptionAlert avoid deprecated warning
    completionHandler(options);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))completionHandler {
    (void)(center);
    last_notification_response_at = monotonic();
    char *identifier = strdup(response.notification.request.identifier.UTF8String);
    char *action_identifier = strdup(response.actionIdentifier.UTF8String);
    const char *event = "button";
    if ([response.actionIdentifier isEqualToString:UNNotificationDefaultActionIdentifier]) {
        event = "activated";
    } else if ([response.actionIdentifier isEqualToString:UNNotificationDismissActionIdentifier]) {
        // Crapple never actually sends this event on macOS
        event = "closed";
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      do_notification_callback(identifier, event, action_identifier);
      free(identifier);
      free(action_identifier);
    });
    completionHandler();
}
@end

static UNUserNotificationCenter *
get_notification_center_safely(void) {
    NSBundle *b = [NSBundle mainBundle];
    // when bundleIdentifier is nil currentNotificationCenter crashes instead
    // of returning nil. Apple...purveyor of shiny TOYS
    if (!b || !b.bundleIdentifier) return nil;
    UNUserNotificationCenter *center = nil;
    @try {
        center = [UNUserNotificationCenter currentNotificationCenter];
    } @catch (NSException *e) {
        log_error("Failed to get current UNUserNotificationCenter object with error: %s (%s)", [[e name] UTF8String], [[e reason] UTF8String]);
    }
    return center;
}

static bool
ident_in_list_of_notifications(NSString *ident, NSArray<UNNotification *> *list) {
    for (UNNotification *n in list) {
        if ([[[n request] identifier] isEqualToString:ident]) return true;
    }
    return false;
}

void
cocoa_report_live_notifications(const char *ident) {
    do_notification_callback(ident, "live", ident ? ident : "");
}

static bool
remove_delivered_notification(const char *identifier) {
    UNUserNotificationCenter *center = get_notification_center_safely();
    if (!center) return false;
    char *ident = strdup(identifier);
    [center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *notifications) {
      if (ident_in_list_of_notifications(@(ident), notifications)) { [center removeDeliveredNotificationsWithIdentifiers:@[ @(ident) ]]; }
      free(ident);
    }];
    return true;
}

static bool
live_delivered_notifications(void) {
    UNUserNotificationCenter *center = get_notification_center_safely();
    if (!center) return false;
    [center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *notifications) {
      @autoreleasepool {
          NSMutableString *buffer = [NSMutableString stringWithCapacity:1024]; // autoreleased
          for (UNNotification *n in notifications) [buffer appendFormat:@"%@,", [[n request] identifier]];
          const char *val = [buffer UTF8String];
          set_cocoa_pending_action(COCOA_NOTIFICATION_UNTRACKED, val ? val : "");
      }
    }];
    return true;
}

static void
schedule_notification(
    const char *appname,
    const char *identifier,
    const char *title,
    const char *body,
    const char *image_path,
    int urgency,
    const char *category_id,
    bool muted) {
    @autoreleasepool {
        UNUserNotificationCenter *center = get_notification_center_safely();
        if (!center) return;
        // Configure the notification's payload.
        UNMutableNotificationContent *content = [[[UNMutableNotificationContent alloc] init] autorelease];
        if (title) content.title = @(title);
        if (body) content.body = @(body);
        if (appname) content.threadIdentifier = @(appname);
        if (category_id) content.categoryIdentifier = @(category_id);
        if (!muted) content.sound = [UNNotificationSound defaultSound];
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 120000
        switch (urgency) {
            case 0: content.interruptionLevel = UNNotificationInterruptionLevelPassive;
            case 2: content.interruptionLevel = UNNotificationInterruptionLevelCritical;
            default: content.interruptionLevel = UNNotificationInterruptionLevelActive;
        }
#else
        if ([content respondsToSelector:@selector(interruptionLevel)]) {
            NSUInteger level = 1;
            if (urgency == 0) level = 0;
            else if (urgency == 2) level = 3;
            [content setValue:@(level) forKey:@"interruptionLevel"];
        }
#endif
        if (image_path) {
            @try {
                NSError *error;
                NSURL *image_url = [NSURL fileURLWithFileSystemRepresentation:image_path isDirectory:NO relativeToURL:nil]; // autoreleased
                UNNotificationAttachment *attachment = [UNNotificationAttachment attachmentWithIdentifier:@"image"
                                                                                                      URL:image_url
                                                                                                  options:nil
                                                                                                    error:&error]; // autoreleased
                if (attachment) {
                    content.attachments = @[ attachment ];
                } else NSLog(@"Error attaching image %@ to notification: %@", @(image_path), error.localizedDescription);
            } @catch (NSException *exc) { NSLog(@"Creating image attachment %@ for notification failed with error: %@", @(image_path), exc.reason); }
        }

        // Deliver the notification
        static unsigned long counter = 1;
        UNNotificationRequest *request =
            [UNNotificationRequest requestWithIdentifier:(identifier ? @(identifier) : [NSString stringWithFormat:@"Id_%lu", counter++])
                                                 content:content
                                                 trigger:nil];
        char *duped_ident = strdup(identifier ? identifier : "");
        [center addNotificationRequest:request
                 withCompletionHandler:^(NSError *_Nullable error) {
                   if (error != nil) log_error("Failed to show notification: %s", [[error localizedDescription] UTF8String]);
                   bool ok = error == nil;
                   dispatch_async(dispatch_get_main_queue(), ^{
                     do_notification_callback(duped_ident, ok ? "created" : "creation_failed", "");
                     free(duped_ident);
                   });
                 }];
    }
}


typedef struct {
    char *identifier, *title, *body, *appname, *image_path, *category_id;
    int urgency;
    bool muted;
} QueuedNotification;

typedef struct {
    QueuedNotification *notifications;
    size_t count, capacity;
} NotificationQueue;
static NotificationQueue notification_queue = {0};

static void
queue_notification(
    const char *appname,
    const char *identifier,
    const char *title,
    const char *body,
    const char *image_path,
    int urgency,
    const char *category_id,
    bool muted) {
    ensure_space_for((&notification_queue), notifications, QueuedNotification, notification_queue.count + 16, capacity, 16, true);
    QueuedNotification *n = notification_queue.notifications + notification_queue.count++;
#define d(x) n->x = (x && x[0]) ? strdup(x) : NULL;
    d(appname);
    d(identifier);
    d(title);
    d(body);
    d(image_path);
    d(category_id);
#undef d
    n->urgency = urgency;
    n->muted = muted;
}

static void
drain_pending_notifications(BOOL granted) {
    if (granted) {
        for (size_t i = 0; i < notification_queue.count; i++) {
            QueuedNotification *n = notification_queue.notifications + i;
            schedule_notification(n->appname, n->identifier, n->title, n->body, n->image_path, n->urgency, n->category_id, n->muted);
        }
    }
    while (notification_queue.count) {
        QueuedNotification *n = notification_queue.notifications + --notification_queue.count;
        if (!granted) do_notification_callback(n->identifier, "creation_failed", "");
        free(n->identifier);
        free(n->title);
        free(n->body);
        free(n->appname);
        free(n->image_path);
        free(n->category_id);
        memset(n, 0, sizeof(QueuedNotification));
    }
}

static PyObject *
cocoa_remove_delivered_notification(PyObject *self UNUSED, PyObject *x) {
    if (!PyUnicode_Check(x)) {
        PyErr_SetString(PyExc_TypeError, "identifier must be a string");
        return NULL;
    }
    if (remove_delivered_notification(PyUnicode_AsUTF8(x))) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static PyObject *
cocoa_live_delivered_notifications(PyObject *self UNUSED, PyObject *x UNUSED) {
    if (live_delivered_notifications()) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static UNNotificationCategory *
category_from_python(PyObject *p) {
    RAII_PyObject(button_ids, PyObject_GetAttrString(p, "button_ids"));
    RAII_PyObject(buttons, PyObject_GetAttrString(p, "buttons"));
    RAII_PyObject(id, PyObject_GetAttrString(p, "id"));
    NSMutableArray<UNNotificationAction *> *actions = [NSMutableArray arrayWithCapacity:PyTuple_GET_SIZE(buttons)];
    for (int i = 0; i < PyTuple_GET_SIZE(buttons); i++)
        [actions addObject:[UNNotificationAction actionWithIdentifier:@(PyUnicode_AsUTF8(PyTuple_GET_ITEM(button_ids, i)))
                                                                title:@(PyUnicode_AsUTF8(PyTuple_GET_ITEM(buttons, i)))
                                                              options:UNNotificationActionOptionNone]];

    return [UNNotificationCategory categoryWithIdentifier:@(PyUnicode_AsUTF8(id)) actions:actions intentIdentifiers:@[] options:0];
}

static bool
set_notification_categories(UNUserNotificationCenter *center, PyObject *categories) {
    NSMutableArray<UNNotificationCategory *> *ans = [NSMutableArray arrayWithCapacity:PyTuple_GET_SIZE(categories)];
    for (int i = 0; i < PyTuple_GET_SIZE(categories); i++) {
        UNNotificationCategory *c = category_from_python(PyTuple_GET_ITEM(categories, i));
        if (!c) return false;
        [ans addObject:c];
    }
    [center setNotificationCategories:[NSSet setWithArray:ans]];
    return true;
}

static PyObject *
cocoa_send_notification(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    const char *identifier = "", *title = "", *body = "", *appname = "", *image_path = "";
    int urgency = 1;
    PyObject *category, *categories;
    int muted = 0;
    static const char *kwlist[] = {"appname", "identifier", "title", "body", "category", "categories", "image_path", "urgency", "muted", NULL};
    if (!PyArg_ParseTupleAndKeywords(
            args,
            kw,
            "ssssOO!|sip",
            (char **)kwlist,
            &appname,
            &identifier,
            &title,
            &body,
            &category,
            &PyTuple_Type,
            &categories,
            &image_path,
            &urgency,
            &muted))
        return NULL;

    UNUserNotificationCenter *center = get_notification_center_safely();
    if (!center) Py_RETURN_NONE;
    if (!center.delegate) center.delegate = [[NotificationDelegate alloc] init];
    if (PyObject_IsTrue(categories))
        if (!set_notification_categories(center, categories)) return NULL;
    RAII_PyObject(category_id, PyObject_GetAttrString(category, "id"));
    queue_notification(appname, identifier, title, body, image_path, urgency, PyUnicode_AsUTF8(category_id), muted);

    // The badge permission needs to be requested as well, even though it is not used,
    // otherwise macOS refuses to show the preference checkbox for enable/disable notification sound.
    [center requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound | UNAuthorizationOptionBadge)
                          completionHandler:^(BOOL granted, NSError *_Nullable error) {
                            if (!granted) {
                                if (error != nil) log_error("Failed to request permission for showing notification: %s", [[error localizedDescription] UTF8String]);
                                else log_error("Desktop notification permission denied. Enable notifications for Silkie in System Settings > Notifications.");
                            }
                            dispatch_async(dispatch_get_main_queue(), ^{ drain_pending_notifications(granted); });
                          }];
    Py_RETURN_NONE;
}

@interface ServiceProvider : NSObject
@end

@implementation ServiceProvider

- (BOOL)openTab:(NSPasteboard *)pasteboard userData:(NSString *)UNUSED userData error:(NSError **)UNUSED error {
    return [self openDirsFromPasteboard:pasteboard type:NEW_TAB_WITH_WD];
}

- (BOOL)openOSWindow:(NSPasteboard *)pasteboard userData:(NSString *)UNUSED userData error:(NSError **)UNUSED error {
    return [self openDirsFromPasteboard:pasteboard type:NEW_OS_WINDOW_WITH_WD];
}

- (BOOL)openDirsFromPasteboard:(NSPasteboard *)pasteboard type:(int)type {
    NSDictionary *options = @{NSPasteboardURLReadingFileURLsOnlyKey : @YES};
    NSArray *filePathArray = [pasteboard readObjectsForClasses:[NSArray arrayWithObject:[NSURL class]] options:options];
    NSMutableArray<NSString *> *dirPathArray = [NSMutableArray arrayWithCapacity:[filePathArray count]];
    for (NSURL *url in filePathArray) {
        NSString *path = [url path];
        BOOL isDirectory = NO;
        if ([[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&isDirectory]) {
            if (!isDirectory) path = [path stringByDeletingLastPathComponent];
            if (![dirPathArray containsObject:path]) [dirPathArray addObject:path];
        }
    }
    if ([dirPathArray count] > 0) {
        // Colons are not valid in paths under macOS.
        set_cocoa_pending_action(type, [[dirPathArray componentsJoinedByString:@":"] UTF8String]);
    }
    return YES;
}

- (BOOL)openFileURLs:(NSPasteboard *)pasteboard userData:(NSString *)UNUSED userData error:(NSError **)UNUSED error {
    NSDictionary *options = @{NSPasteboardURLReadingFileURLsOnlyKey : @YES};
    NSArray *urlArray = [pasteboard readObjectsForClasses:[NSArray arrayWithObject:[NSURL class]] options:options];
    for (NSURL *url in urlArray) {
        NSString *path = [url path];
        if ([[NSFileManager defaultManager] fileExistsAtPath:path]) {
            set_cocoa_pending_action(LAUNCH_URLS, [[[NSURL fileURLWithPath:path] absoluteString] UTF8String]);
        }
    }
    return YES;
}

- (void)quickAccessTerminal:(NSPasteboard *)pboard userData:(NSString *)userData error:(NSString **)error {
    // we ignore event during application launch as it will cause the window to be shown and hidden
    static bool is_first_event = true;
    if (!is_first_event || monotonic() >= s_double_to_monotonic_t(2.0)) { call_boss(quick_access_terminal_invoked, NULL); }
    is_first_event = false;
}
@end

// global menu {{{

static void
add_user_global_menu_entry(struct MenuItem *e, NSMenu *bar, size_t action_index) {
    NSMenu *parent = bar;
    UserMenuItem *final_item = nil;
    GlobalMenuTarget *global_menu_target = [GlobalMenuTarget shared_instance];
    for (size_t i = 0; i < e->location_count; i++) {
        NSMenuItem *item = [parent itemWithTitle:@(e->location[i])];
        if (!item) {
            final_item = [[UserMenuItem alloc] initWithTitle:@(e->location[i]) action:@selector(user_menu_action:) keyEquivalent:@""];
            final_item.target = global_menu_target;
            [parent addItem:final_item];
            item = final_item;
            [final_item release];
        }
        if (i + 1 < e->location_count) {
            if (![item hasSubmenu]) {
                NSMenu *sub_menu = [[NSMenu alloc] initWithTitle:item.title];
                [item setSubmenu:sub_menu];
                [sub_menu release];
            }
            parent = [item submenu];
            if (!parent) return;
        }
    }
    if (final_item != nil) { final_item.action_index = action_index; }
}

static void
add_user_global_menu_entries(NSMenu *bar) {
    if (OPT(global_menu.entries)) {
        for (size_t i = 0; i < OPT(global_menu.count); i++) {
            struct MenuItem *e = OPT(global_menu.entries) + i;
            if (e->definition && e->location && e->location_count > 1) { add_user_global_menu_entry(e, bar, i); }
        }
    }
}

static void
remove_user_global_menu_entries(NSMenu *menu) {
    for (NSInteger i = [menu numberOfItems] - 1; i >= 0; i--) {
        NSMenuItem *item = [menu itemAtIndex:i];
        if ([item isKindOfClass:[UserMenuItem class]]) [menu removeItem:item];
        else if ([item hasSubmenu]) remove_user_global_menu_entries([item submenu]);
    }
}

static GlobalShortcut*
global_shortcut_for_action(GlobalShortcuts *shortcuts, SEL action) {
#define Q(x) if (action == @selector(x:)) return &shortcuts->x;
    Q(new_os_window); Q(close_os_window); Q(close_tab); Q(edit_config_file); Q(open_settings); Q(reload_config);
    Q(previous_tab); Q(next_tab); Q(new_tab); Q(split_pane_horizontally); Q(split_pane_vertically); Q(close_window); Q(kill_window); Q(reset_terminal);
    Q(clear_terminal_and_scrollback); Q(clear_screen); Q(clear_scrollback); Q(clear_last_command);
    Q(toggle_macos_secure_keyboard_entry); Q(toggle_fullscreen); Q(open_kitty_website);
    Q(hide_macos_app); Q(hide_macos_other_apps); Q(minimize_macos_window); Q(quit); Q(search_scrollback);
    Q(macos_cycle_through_os_windows); Q(macos_cycle_through_os_windows_backwards);
    Q(paste_from_clipboard); Q(copy_or_noop);
    Q(find); Q(find_next); Q(find_previous); Q(find_selection);
#undef Q
    return NULL;
}



// The menu items we create that have global shortcuts and the shortcuts
// that were applied to them.
static NSMutableArray<NSMenuItem*> *global_shortcut_menu_items = nil;
static GlobalShortcuts applied_global_shortcuts;

// The items of the Find menu show and take their keys only while the focused window does not send them to its
// program, see find_keys_to_terminal. A key equivalent of a menu item never reaches the terminal, as the menu bar
// gets keys first, see the key down monitor in glfw/cocoa_init.m. The items work when clicked either way.
static bool find_shortcuts_active = true;

static bool
is_find_action(SEL action) {
    return action == @selector(find:) || action == @selector(find_next:) || action == @selector(find_previous:) || action == @selector(find_selection:);
}

static void
apply_find_shortcuts_state(void) {
    for (NSMenuItem *item in global_shortcut_menu_items) {
        if (!is_find_action(item.action)) continue;
        GlobalShortcut *gs = global_shortcut_for_action(&global_shortcuts, item.action);
        if (!gs) continue;
        [item setKeyEquivalent:find_shortcuts_active ? @(gs->key) : @""];
        [item setKeyEquivalentModifierMask:find_shortcuts_active ? gs->mods : 0];
    }
}

static PyObject *
cocoa_set_find_shortcuts_active(PyObject *self UNUSED, PyObject *active) {
    const bool val = PyObject_IsTrue(active);
    if (val != find_shortcuts_active) {
        find_shortcuts_active = val;
        apply_find_shortcuts_state();
    }
    Py_RETURN_NONE;
}

static bool
menu_item_has_shortcut(NSMenuItem *item, const GlobalShortcut *gs) {
    return [item.keyEquivalent isEqualToString:@(gs->key)] && item.keyEquivalentModifierMask == gs->mods;
}

static void
add_application_command(GlobalMenu *bar, NSMenu *menu, NSString *title, NSString *name, NSString *key, NSEventModifierFlags mods) {
    NSMenuItem *item = [menu addItemWithTitle:title action:@selector(run_application_command:) keyEquivalent:@""];
    item.target = [GlobalMenuTarget shared_instance];
    item.representedObject = @[name, key];
    item.keyEquivalentModifierMask = mods;
    [bar.applicationItems addObject:item];
}

static void
update_global_shortcuts_in_menu(void) {
    // Cocoa modifies some of our menu items, for example, it gives Enter Full
    // Screen the Globe+F shortcut and moves our shortcut to a hidden copy of the
    // item. So only change shortcuts that were actually changed in the config
    // and change them on whichever item has the old shortcut, see
    // https://github.com/kovidgoyal/kitty/issues/10793
    for (NSMenuItem *item in global_shortcut_menu_items) {
        GlobalShortcut *gs = global_shortcut_for_action(&global_shortcuts, item.action);
        GlobalShortcut *old = global_shortcut_for_action(&applied_global_shortcuts, item.action);
        if (!gs || !old || (strcmp(gs->key, old->key) == 0 && gs->mods == old->mods)) continue;
        NSMenuItem *target_item = item;
        if (!menu_item_has_shortcut(item, old)) {
            for (NSMenuItem *q in [item.menu itemArray]) {
                if (q != item && q.action == item.action && q.target == item.target && menu_item_has_shortcut(q, old)) { target_item = q; break; }
            }
        }
        [target_item setKeyEquivalent:@(gs->key)];
        [target_item setKeyEquivalentModifierMask:gs->mods];
    }
    applied_global_shortcuts = global_shortcuts;
    apply_find_shortcuts_state();
}

static void
cocoa_create_global_menu(void) {
    NSString *app_name = find_app_name();
    GlobalMenu *bar = [[GlobalMenu alloc] init];
    bar.applicationItems = [NSMutableArray array];
    GlobalMenuTarget *global_menu_target = [GlobalMenuTarget shared_instance];
    [NSApp setMainMenu:bar];
    if (global_shortcut_menu_items) [global_shortcut_menu_items removeAllObjects];
    else global_shortcut_menu_items = [[NSMutableArray alloc] init];

#define MENU_ITEM(menu, title, name)                                                                                         \
    {                                                                                                                        \
        NSMenuItem *__mi = [menu addItemWithTitle:title action:@selector(name:) keyEquivalent:@(global_shortcuts.name.key)]; \
        [__mi setKeyEquivalentModifierMask:global_shortcuts.name.mods];                                                      \
        [__mi setTarget:global_menu_target];                                                                                 \
        [global_shortcut_menu_items addObject:__mi];                                                                         \
    }

    NSMenuItem *appMenuItem = [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""];
    NSMenu *appMenu = [[NSMenu alloc] init];
    [appMenuItem setSubmenu:appMenu];

    NSString *about_title = [NSString stringWithFormat:@"About %@", app_name];
    [[appMenu addItemWithTitle:about_title action:@selector(show_about_panel:) keyEquivalent:@""] setTarget:global_menu_target];
    [appMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(appMenu, @"Settings…", open_settings);
    MENU_ITEM(appMenu, @"Edit Config File…", edit_config_file);
    MENU_ITEM(appMenu, @"Reload Config", reload_config);
    [appMenu addItem:[NSMenuItem separatorItem]];

    NSMenu *servicesMenu = [[NSMenu alloc] init];
    [NSApp setServicesMenu:servicesMenu];
    [[appMenu addItemWithTitle:@"Services" action:NULL keyEquivalent:@""] setSubmenu:servicesMenu];
    [servicesMenu release];
    [appMenu addItem:[NSMenuItem separatorItem]];

    MENU_ITEM(appMenu, ([NSString stringWithFormat:@"Hide %@", app_name]), hide_macos_app);
    MENU_ITEM(appMenu, @"Hide Others", hide_macos_other_apps);
    [appMenu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];

    MENU_ITEM(appMenu, @"Secure Keyboard Entry", toggle_macos_secure_keyboard_entry);
    [appMenu addItem:[NSMenuItem separatorItem]];

    MENU_ITEM(appMenu, ([NSString stringWithFormat:@"Quit %@", app_name]), quit);
    [appMenu release];

    const NSEventModifierFlags command = NSEventModifierFlagCommand;
    const NSEventModifierFlags shifted_command = command | NSEventModifierFlagShift;
    NSMenuItem *fileMenuItem = [bar addItemWithTitle:@"File" action:NULL keyEquivalent:@""];
    NSMenu *fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
    fileMenu.delegate = bar;
    [fileMenuItem setSubmenu:fileMenu];
    add_application_command(bar, fileMenu, @"Open…", @"open", @"o", command);
    add_application_command(bar, fileMenu, @"Save", @"save", @"s", command);
    add_application_command(bar, fileMenu, @"Save As…", @"save-as", @"s", shifted_command);
    [fileMenu addItem:[NSMenuItem separatorItem]];
    add_application_command(bar, fileMenu, @"Print…", @"print", @"p", command);
    [fileMenu release];

    NSMenuItem *shellMenuItem = [bar addItemWithTitle:@"Shell" action:NULL keyEquivalent:@""];
    NSMenu *shellMenu = [[NSMenu alloc] initWithTitle:@"Shell"];
    shellMenu.delegate = global_menu_target;
    [shellMenuItem setSubmenu:shellMenu];
    MENU_ITEM(shellMenu, @"New Window", new_os_window);
    MENU_ITEM(shellMenu, @"New Tab", new_tab);
    MENU_ITEM(shellMenu, @"Split Pane Horizontally", split_pane_horizontally);
    MENU_ITEM(shellMenu, @"Split Pane Vertically", split_pane_vertically);
    [shellMenu addItem:[NSMenuItem separatorItem]];
    [[shellMenu addItemWithTitle:@"Pair Programming" action:@selector(toggle_pair_programming:) keyEquivalent:@""] setTarget:global_menu_target];
    NSMenuItem *trial = [shellMenu addItemWithTitle:@"Input Trial…" action:@selector(toggle_input_trial:) keyEquivalent:@"i"];
    trial.target = global_menu_target;
    trial.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift;
    [[shellMenu addItemWithTitle:@"Assign Keyboard to Pane…" action:@selector(assign_keyboard_to_pane:) keyEquivalent:@""] setTarget:global_menu_target];
    [shellMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(shellMenu, @"Close Window", close_os_window);
    MENU_ITEM(shellMenu, @"Close Tab", close_tab);
    MENU_ITEM(shellMenu, @"Close Pane", close_window);
    MENU_ITEM(shellMenu, @"Kill Pane", kill_window);
    [shellMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(shellMenu, @"Reset", reset_terminal);
    [shellMenu release];
    NSMenuItem *editMenuItem = [bar addItemWithTitle:@"Edit" action:NULL keyEquivalent:@""];
    NSMenu *editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editMenuItem setSubmenu:editMenu];
    MENU_ITEM(editMenu, @"Clear to Start", clear_terminal_and_scrollback);
    MENU_ITEM(editMenu, @"Clear Scrollback", clear_scrollback);
    MENU_ITEM(editMenu, @"Clear Screen", clear_screen);
    MENU_ITEM(editMenu, @"Clear Last Command", clear_last_command);
    [editMenu addItem:[NSMenuItem separatorItem]];
    add_application_command(bar, editMenu, @"Undo", @"undo", @"z", command);
    add_application_command(bar, editMenu, @"Redo", @"redo", @"z", shifted_command);
    [editMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *findMenuItem = [editMenu addItemWithTitle:@"Find" action:NULL keyEquivalent:@""];
    NSMenu *findMenu = [[NSMenu alloc] initWithTitle:@"Find"];
    findMenu.delegate = bar;
    [findMenuItem setSubmenu:findMenu];
    MENU_ITEM(findMenu, @"Find…", find);
    MENU_ITEM(findMenu, @"Find Next", find_next);
    MENU_ITEM(findMenu, @"Find Previous", find_previous);
    MENU_ITEM(findMenu, @"Use Selection for Find", find_selection);
    add_application_command(bar, findMenu, @"Find and Replace…", @"find-replace", @"", 0);
    [findMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(findMenu, @"Search Scrollback in Pager", search_scrollback);
    [findMenu release];
    apply_find_shortcuts_state();
    [editMenu addItem:[NSMenuItem separatorItem]];
    // Text fields and subscribed terminal views handle these through the responder chain.
    bar.cutItem = [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    MENU_ITEM(editMenu, @"Copy", copy_or_noop);
    MENU_ITEM(editMenu, @"Paste", paste_from_clipboard);
    bar.selectAllItem = [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editMenu.delegate = bar;
    [editMenu release];

    NSMenuItem *windowMenuItem = [bar addItemWithTitle:@"Window" action:NULL keyEquivalent:@""];
    NSMenu *windowMenu = [[NSMenu alloc] initWithTitle:@"Window"];
    [windowMenuItem setSubmenu:windowMenu];

    MENU_ITEM(windowMenu, @"Minimize", minimize_macos_window);
    [windowMenu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [windowMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(windowMenu, @"Cycle Through Windows", macos_cycle_through_os_windows);
    MENU_ITEM(windowMenu, @"Cycle Through Windows Backwards", macos_cycle_through_os_windows_backwards);
    [windowMenu addItem:[NSMenuItem separatorItem]];
    [windowMenu addItemWithTitle:@"Bring All to Front" action:@selector(arrangeInFront:) keyEquivalent:@""];

    [windowMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(windowMenu, @"Show Previous Tab", previous_tab);
    MENU_ITEM(windowMenu, @"Show Next Tab", next_tab);
    [[windowMenu addItemWithTitle:@"Move Tab to New Window" action:@selector(detach_tab:) keyEquivalent:@""] setTarget:global_menu_target];
    if (native_ui_backend()) {
        // Handled by the key window, these work on the native tab bar
        [windowMenu addItemWithTitle:@"Merge All Windows" action:@selector(mergeAllWindows:) keyEquivalent:@""];
        [windowMenu addItemWithTitle:@"Show Tab Bar" action:@selector(toggleTabBar:) keyEquivalent:@""];
        [windowMenu addItemWithTitle:@"Show All Tabs" action:@selector(toggleTabOverview:) keyEquivalent:@""];
    }

    [windowMenu addItem:[NSMenuItem separatorItem]];
    MENU_ITEM(windowMenu, @"Enter Full Screen", toggle_fullscreen);
    [NSApp setWindowsMenu:windowMenu];
    [windowMenu release];

    native_ui_cocoa_add_menus(bar);

    NSMenuItem *helpMenuItem = [bar addItemWithTitle:@"Help" action:NULL keyEquivalent:@""];
    NSMenu *helpMenu = [[NSMenu alloc] initWithTitle:@"Help"];
    [helpMenuItem setSubmenu:helpMenu];

    MENU_ITEM(helpMenu, @"Visit Silkie Website", open_kitty_website);
    [NSApp setHelpMenu:helpMenu];
    [helpMenu release];

    add_user_global_menu_entries(bar);
    [bar release];
    applied_global_shortcuts = global_shortcuts;


    class_addMethod(object_getClass([NSApp delegate]), @selector(applicationDockMenu:), (IMP)get_dock_menu, "@@:@");


    [NSApp setServicesProvider:[[[ServiceProvider alloc] init] autorelease]];

#undef MENU_ITEM
}

void
cocoa_application_lifecycle_event(bool application_launch_finished) {
    if (!application_launch_finished) cocoa_create_global_menu(); // applicationWillFinishLaunching
}

void
cocoa_update_menu_bar_title(PyObject *pytitle) {
    if (!pytitle) return;
    NSString *title = nil;
    if (OPT(macos_menubar_title_max_length) > 0 && PyUnicode_GetLength(pytitle) > OPT(macos_menubar_title_max_length)) {
        static char fmt[64];
        snprintf(fmt, sizeof(fmt), "%%%ld.%ldU%%s", OPT(macos_menubar_title_max_length), OPT(macos_menubar_title_max_length));
        RAII_PyObject(st, PyUnicode_FromFormat(fmt, pytitle, "…"));
        if (st) title = @(PyUnicode_AsUTF8(st));
        else PyErr_Print();
    } else {
        title = @(PyUnicode_AsUTF8(pytitle));
    }
    if (!title) return;
    NSString *menuTitle = [NSString stringWithFormat:@" :: %@", title];
    if (title_menu != NULL) {
        [[title_menu submenu] setTitle:menuTitle];
    } else {
        NSMenu *bar = [NSApp mainMenu];
        title_menu = [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""];
        NSMenu *m = [[NSMenu alloc] initWithTitle:menuTitle];
        [title_menu setSubmenu:m];
        [m release];
    }
}

void
cocoa_clear_global_shortcuts(void) {
    memset(&global_shortcuts, 0, sizeof(global_shortcuts));
}

void
cocoa_recreate_global_menu(void) {
    if (title_menu != NULL) {
        NSMenu *bar = [NSApp mainMenu];
        [bar removeItem:title_menu];
    }
    title_menu = NULL;
    if (secure_input_title_menu != NULL) {
        NSMenu *bar = [NSApp mainMenu];
        [bar removeItem:secure_input_title_menu];
    }
    secure_input_title_menu = NULL;
    // Update the existing menu in place rather than replacing it, as replacing
    // the main menu and windows menu breaks the Globe key shortcuts that
    // Cocoa injects into the windows menu, see https://github.com/kovidgoyal/kitty/issues/10793
    NSMenu *bar = [NSApp mainMenu];
    if (bar) {
        update_global_shortcuts_in_menu();
        remove_user_global_menu_entries(bar);
        add_user_global_menu_entries(bar);
    } else cocoa_create_global_menu();
    SecureKeyboardEntryController *k = [SecureKeyboardEntryController sharedInstance];
    update_secure_input_menu_bar_indicator(k.isDesired);
}


// }}}

#define NSLeftAlternateKeyMask (0x000020 | NSEventModifierFlagOption)
#define NSRightAlternateKeyMask (0x000040 | NSEventModifierFlagOption)

bool
cocoa_alt_option_key_pressed(NSUInteger flags) {
    NSUInteger q = (OPT(macos_option_as_alt) == 1) ? NSRightAlternateKeyMask : NSLeftAlternateKeyMask;
    return (q & flags) == q;
}

void
cocoa_toggle_secure_keyboard_entry(void) {
    SecureKeyboardEntryController *k = [SecureKeyboardEntryController sharedInstance];
    [k toggle];
    [[NSUserDefaults standardUserDefaults] setBool:k.isDesired forKey:@"SecureKeyboardEntry"];
    update_secure_input_menu_bar_indicator(k.isDesired);
}

void
cocoa_hide(void) {
    [[NSApplication sharedApplication] performSelectorOnMainThread:@selector(hide:) withObject:nil waitUntilDone:NO];
}

void
cocoa_hide_others(void) {
    [[NSApplication sharedApplication] performSelectorOnMainThread:@selector(hideOtherApplications:) withObject:nil waitUntilDone:NO];
}

void
cocoa_minimize(void *w) {
    NSWindow *window = (NSWindow *)w;
    if (window && !window.miniaturized) [window performSelectorOnMainThread:@selector(performMiniaturize:) withObject:nil waitUntilDone:NO];
}

void
cocoa_focus_window(void *w) {
    NSWindow *window = (NSWindow *)w;
    [window makeKeyWindow];
}

long
cocoa_window_number(void *w) {
    NSWindow *window = (NSWindow *)w;
    return [window windowNumber];
}

size_t
cocoa_get_workspace_ids(void *w, size_t *workspace_ids, size_t array_sz) {
    NSWindow *window = (NSWindow *)w;
    if (!window) return 0;
    NSArray *window_array = @[ @([window windowNumber]) ];
    CFArrayRef spaces = CGSCopySpacesForWindows(_CGSDefaultConnection(), kCGSSpaceAll, (__bridge CFArrayRef)window_array);
    CFIndex ans = CFArrayGetCount(spaces);
    if (ans > 0) {
        for (CFIndex i = 0; i < MIN(ans, (CFIndex)array_sz); i++) {
            NSNumber *s = (NSNumber *)CFArrayGetValueAtIndex(spaces, i);
            workspace_ids[i] = [s intValue];
        }
    } else ans = 0;
    CFRelease(spaces);
    return ans;
}

static PyObject *
cocoa_get_lang(PyObject UNUSED *self, PyObject *args UNUSED) {
    @autoreleasepool {
        NSString *lang_code = [[NSLocale currentLocale] languageCode];
        NSString *country_code = [[NSLocale currentLocale] objectForKey:NSLocaleCountryCode];
        NSString *identifier = [[NSLocale currentLocale] localeIdentifier];
        return Py_BuildValue(
            "sss", lang_code ? [lang_code UTF8String] : "", country_code ? [country_code UTF8String] : "", identifier ? [identifier UTF8String] : "");
    } // autoreleasepool
}

monotonic_t
cocoa_cursor_blink_interval(void) {
    @autoreleasepool {
        NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
        double on_period_ms = [defaults doubleForKey:@"NSTextInsertionPointBlinkPeriodOn"];
        double off_period_ms = [defaults doubleForKey:@"NSTextInsertionPointBlinkPeriodOff"];
        double period_ms = [defaults doubleForKey:@"NSTextInsertionPointBlinkPeriod"];
        double max_value = 60 * 1000.0, ans = -1.0;
        if (on_period_ms != 0. || off_period_ms != 0.) {
            ans = on_period_ms + off_period_ms;
        } else if (period_ms != 0.) {
            ans = period_ms;
        }
        return ans > max_value ? 0ll : ms_double_to_monotonic_t(ans);

    } // autoreleasepool
}

void
cocoa_set_activation_policy(bool hide_from_tasks) {
    [NSApp setActivationPolicy:(hide_from_tasks ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular)];
}

static PyObject *
cocoa_set_url_handler(PyObject UNUSED *self, PyObject *args) {
    @autoreleasepool {
        const char *url_scheme = NULL, *bundle_id = NULL;
        if (!PyArg_ParseTuple(args, "s|z", &url_scheme, &bundle_id)) return NULL;
        if (!url_scheme || url_scheme[0] == '\0') {
            PyErr_SetString(PyExc_TypeError, "Empty url scheme");
            return NULL;
        }

        NSString *scheme = [NSString stringWithUTF8String:url_scheme];
        NSString *identifier = @"";
        if (!bundle_id) {
            identifier = [[NSBundle mainBundle] bundleIdentifier];
            if (!identifier || identifier.length == 0) identifier = @"com.goblinreactor.silkie";
        } else if (bundle_id[0] != '\0') {
            identifier = [NSString stringWithUTF8String:bundle_id];
        }
        // This API has been marked as deprecated. It will need to be replaced when a new approach is available.
        OSStatus err = LSSetDefaultHandlerForURLScheme((CFStringRef)scheme, (CFStringRef)identifier);
        if (err == noErr) Py_RETURN_NONE;
        PyErr_Format(PyExc_OSError, "Failed to set default handler with error code: %d", err);
        return NULL;
    } // autoreleasepool
}

static PyObject *
cocoa_set_app_icon(PyObject UNUSED *self, PyObject *args) {
    @autoreleasepool {
        const char *icon_path = NULL, *app_path = NULL;
        if (!PyArg_ParseTuple(args, "s|z", &icon_path, &app_path)) return NULL;
        if (!icon_path || icon_path[0] == '\0') {
            PyErr_SetString(PyExc_TypeError, "Empty icon file path");
            return NULL;
        }
        NSString *custom_icon_path = [NSString stringWithUTF8String:icon_path];
        if (![[NSFileManager defaultManager] fileExistsAtPath:custom_icon_path]) {
            PyErr_Format(PyExc_FileNotFoundError, "Icon file not found: %s", [custom_icon_path UTF8String]);
            return NULL;
        }

        NSString *bundle_path = @"";
        if (!app_path) {
            bundle_path = [[NSBundle mainBundle] bundlePath];
            if (!bundle_path || bundle_path.length == 0) bundle_path = @"/Applications/kitty.app";
            // When compiled from source and run from the launcher folder the bundle path should be `kitty.app` in it
            if (![bundle_path hasSuffix:@".app"]) {
                NSString *launcher_app_path = [bundle_path stringByAppendingPathComponent:@"kitty.app"];
                bundle_path = @"";
                BOOL is_dir;
                if ([[NSFileManager defaultManager] fileExistsAtPath:launcher_app_path isDirectory:&is_dir] && is_dir &&
                    [[NSWorkspace sharedWorkspace] isFilePackageAtPath:launcher_app_path]) {
                    bundle_path = launcher_app_path;
                }
            }
        } else if (app_path[0] != '\0') {
            bundle_path = [NSString stringWithUTF8String:app_path];
        }
        if (!bundle_path || bundle_path.length == 0 || ![[NSFileManager defaultManager] fileExistsAtPath:bundle_path]) {
            PyErr_Format(PyExc_FileNotFoundError, "Application bundle not found: %s", [bundle_path UTF8String]);
            return NULL;
        }

        NSImage *icon_image = [[NSImage alloc] initWithContentsOfFile:custom_icon_path];
        BOOL result = [[NSWorkspace sharedWorkspace] setIcon:icon_image forFile:bundle_path options:NSExcludeQuickDrawElementsIconCreationOption];
        [icon_image release];
        if (result) Py_RETURN_NONE;
        PyErr_Format(PyExc_OSError, "Failed to set custom icon %s for %s", [custom_icon_path UTF8String], [bundle_path UTF8String]);
        return NULL;

    } // autoreleasepool
}

static NSImage *custom_dock_icon = nil;

static PyObject *
cocoa_set_dock_icon(PyObject UNUSED *self, PyObject *args) {
    @autoreleasepool {
        const char *icon_path = NULL;
        if (!PyArg_ParseTuple(args, "s", &icon_path)) return NULL;
        if (!icon_path || icon_path[0] == '\0') {
            PyErr_SetString(PyExc_TypeError, "Empty icon file path");
            return NULL;
        }
        NSString *custom_icon_path = [NSString stringWithUTF8String:icon_path];
        if ([[NSFileManager defaultManager] fileExistsAtPath:custom_icon_path]) {
            NSImage *icon_image = [[[NSImage alloc] initWithContentsOfFile:custom_icon_path] autorelease];
            [NSApplication sharedApplication].applicationIconImage = icon_image;
            if (custom_dock_icon) [custom_dock_icon release];
            custom_dock_icon = [icon_image retain];
            Py_RETURN_NONE;
        }
        return NULL;

    } // autoreleasepool
}

static NSSound *beep_sound = nil;

static void
cleanup(void) {
    @autoreleasepool {
        if (dockMenu) [dockMenu release];
        dockMenu = nil;
        if (beep_sound) [beep_sound release];
        beep_sound = nil;

        drain_pending_notifications(NO);
        free(notification_queue.notifications);
        notification_queue.notifications = NULL;
        notification_queue.capacity = 0;

    } // autoreleasepool
}

void
cocoa_system_beep(const char *path) {
    if (!path) {
        NSBeep();
        return;
    }
    static const char *beep_path = NULL;
    if (beep_path != path) {
        if (beep_sound) [beep_sound release];
        beep_sound = [[NSSound alloc] initWithContentsOfFile:@(path) byReference:YES];
    }
    if (beep_sound) [beep_sound play];
    else NSBeep();
}

static void
uncaughtExceptionHandler(NSException *exception) {
    log_error("Unhandled exception in Cocoa: %s", [[exception description] UTF8String]);
    log_error("Stack trace:\n%s", [[exception.callStackSymbols description] UTF8String]);
}

void
cocoa_set_uncaught_exception_handler(void) {
    NSSetUncaughtExceptionHandler(&uncaughtExceptionHandler);
}

static PyObject *
convert_imagerep_to_png(NSBitmapImageRep *rep, const char *output_path) {
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{NSImageCompressionFactor : @1.0}]; // autoreleased

    if (output_path) {
        if (![png writeToFile:@(output_path) atomically:YES]) {
            PyErr_Format(PyExc_OSError, "Failed to write PNG data to %s", output_path);
            return NULL;
        }
        return PyBytes_FromStringAndSize(NULL, 0);
    }
    return PyBytes_FromStringAndSize(png.bytes, png.length);
}

static PyObject *
convert_image_to_png(NSImage *icon, unsigned image_size, const char *output_path) {
    NSRect r = NSMakeRect(0, 0, image_size, image_size);
    RAII_CoreFoundation(CGColorSpaceRef, colorSpace, CGColorSpaceCreateWithName(kCGColorSpaceGenericRGB));
    RAII_CoreFoundation(
        CGContextRef,
        cgContext,
        CGBitmapContextCreate(NULL, image_size, image_size, 8, 4 * image_size, colorSpace, kCGBitmapByteOrderDefault | kCGImageAlphaPremultipliedLast));
    NSGraphicsContext *context = [NSGraphicsContext graphicsContextWithCGContext:cgContext flipped:NO]; // autoreleased
    CGImageRef cg = [icon CGImageForProposedRect:&r context:context hints:nil];
    NSBitmapImageRep *rep = [[[NSBitmapImageRep alloc] initWithCGImage:cg] autorelease];
    return convert_imagerep_to_png(rep, output_path);
}

static PyObject *
render_emoji(NSString *text, unsigned image_size, const char *output_path) {
    NSFont *font = [NSFont fontWithName:@"AppleColorEmoji" size:12];
    CTFontRef ctfont = (__bridge CTFontRef)(font);
    CGFloat line_height = MAX(1, floor(CTFontGetAscent(ctfont) + CTFontGetDescent(ctfont) + MAX(0, CTFontGetLeading(ctfont)) + 0.5));
    CGFloat pts_per_px = CTFontGetSize(ctfont) / line_height;
    CGFloat desired_size = image_size * pts_per_px;
    NSFont *final_font = [NSFont fontWithName:@"AppleColorEmoji" size:desired_size];
    NSAttributedString *attr_string = [[[NSAttributedString alloc] initWithString:text attributes:@{NSFontAttributeName : final_font}] autorelease];
    NSBitmapImageRep *bmp = [[[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nil
                                                                     pixelsWide:image_size
                                                                     pixelsHigh:image_size
                                                                  bitsPerSample:8
                                                                samplesPerPixel:4
                                                                       hasAlpha:YES
                                                                       isPlanar:NO
                                                                 colorSpaceName:NSDeviceRGBColorSpace
                                                                    bytesPerRow:0
                                                                   bitsPerPixel:0] autorelease];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext *context = [NSGraphicsContext graphicsContextWithBitmapImageRep:bmp];
    [NSGraphicsContext setCurrentContext:context];
    [attr_string drawInRect:NSMakeRect(0, 0, image_size, image_size)];
    [NSGraphicsContext restoreGraphicsState];
    return convert_imagerep_to_png(bmp, output_path);
}


static PyObject *
bundle_image_as_png(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    @autoreleasepool {
        const char *b, *output_path = NULL;
        int image_type = 1;
        unsigned image_size = 256;
        static const char *kwlist[] = {"path_or_identifier", "output_path", "image_size", "image_type", NULL};
        if (!PyArg_ParseTupleAndKeywords(args, kw, "s|sIi", (char **)kwlist, &b, &output_path, &image_size, &image_type)) return NULL;
        NSImage *icon = nil;
        switch (image_type) {
            case 0:
            case 1: {
                NSWorkspace *workspace = [NSWorkspace sharedWorkspace]; // autoreleased
                if (image_type == 1) {
                    NSURL *url = [workspace URLForApplicationWithBundleIdentifier:@(b)]; // autoreleased
                    if (!url) {
                        PyErr_Format(PyExc_KeyError, "Failed to find bundle path for identifier: %s", b);
                        return NULL;
                    }
                    icon = [workspace iconForFile:@(url.fileSystemRepresentation)];
                } else icon = [workspace iconForFile:@(b)];
            } break;
            case 2: return render_emoji(@(b), image_size, output_path);
            default:
                if (@available(macOS 11.0, *)) {
                    icon = [NSImage imageWithSystemSymbolName:@(b) accessibilityDescription:@""]; // autoreleased
                } else {
                    PyErr_SetString(PyExc_ValueError, "Your version of macOS is too old to use symbol images, need >= 11.0");
                    return NULL;
                }
                break;
        }
        if (!icon) {
            PyErr_Format(PyExc_ValueError, "Failed to load icon for bundle: %s", b);
            return NULL;
        }
        return convert_image_to_png(icon, image_size, output_path);
    }
}

// Plays a tap of the haptic protocol on the trackpad: generic 0, alignment 1,
// level 2, click 3, complete 4. A trackpad has no tap of its own for the last
// two, so they get the generic one
void
cocoa_haptic_feedback(int which) {
    NSHapticFeedbackPattern pattern;
    switch (which) {
        case 1: pattern = NSHapticFeedbackPatternAlignment; break;
        case 2: pattern = NSHapticFeedbackPatternLevelChange; break;
        default: pattern = NSHapticFeedbackPatternGeneric; break;
    }
    [[NSHapticFeedbackManager defaultPerformer] performFeedbackPattern:pattern performanceTime:NSHapticFeedbackPerformanceTimeNow];
}

static PyObject *
play_system_sound_by_id_async(PyObject *self UNUSED, PyObject *which) {
    if (!PyLong_Check(which)) {
        PyErr_SetString(PyExc_TypeError, "system sound id must be an integer");
        return NULL;
    }
    AudioServicesPlaySystemSound(PyLong_AsUnsignedLong(which));
    Py_RETURN_NONE;
}

// Dock Progress bar {{{
@interface RoundedRectangleView : NSView {
    unsigned intermediate_step;
    CGFloat fill_fraction;
    BOOL is_indeterminate;
}
- (void)animate;
- (BOOL)isIndeterminate;
- (void)setIndeterminate:(BOOL)val;
- (void)setFraction:(CGFloat)fraction;
@end

@implementation RoundedRectangleView

- (void)animate {
    intermediate_step++;
}
- (BOOL)isIndeterminate {
    return is_indeterminate;
}
- (void)setIndeterminate:(BOOL)val {
    if (val != is_indeterminate) {
        is_indeterminate = val;
        intermediate_step = 0;
    }
}
- (void)setFraction:(CGFloat)fraction {
    fill_fraction = fraction;
}


- (void)drawRect:(NSRect)dirtyRect {
    [super drawRect:dirtyRect];

    NSRect bar = NSInsetRect(self.bounds, 4, 4);
    CGFloat cornerRadius = self.bounds.size.height / 4.0;

#define fill(bar) [[NSBezierPath bezierPathWithRoundedRect:bar xRadius:cornerRadius yRadius:cornerRadius] fill]
    // Create the border
    [[[NSColor whiteColor] colorWithAlphaComponent:0.8] setFill];
    fill(bar);
    // Create the background
    [[[NSColor blackColor] colorWithAlphaComponent:0.8] setFill];
    fill(NSInsetRect(bar, 0.5, 0.5));
    // Create the progress
    NSRect bar_progress = NSInsetRect(bar, 1, 1);
    if (intermediate_step) {
        unsigned num_of_steps = 80;
        intermediate_step = intermediate_step % num_of_steps;
        bar_progress.size.width = self.bounds.size.width / 8;
        float frac = intermediate_step / (float)num_of_steps;
        bar_progress.origin.x += (self.bounds.size.width - bar_progress.size.width) * frac;
    } else bar_progress.size.width *= fill_fraction;
    [[NSColor whiteColor] setFill];
    fill(bar_progress);
#undef fill
}

@end
static NSView *dock_content_view = nil;
static NSImageView *dock_image_view = nil;
static RoundedRectangleView *dock_pbar = nil;

static void animate_dock_progress_bar(id_type timer_id UNUSED, void *data UNUSED);

static void
tick_dock_pbar(void) {
    add_main_loop_timer(ms_to_monotonic_t(20), false, animate_dock_progress_bar, NULL, NULL);
}

static void
animate_dock_progress_bar(id_type timer_id UNUSED, void *data UNUSED) {
    if (dock_pbar != nil && [dock_pbar isIndeterminate]) {
        [dock_pbar animate];
        NSDockTile *dockTile = [NSApp dockTile];
        [dockTile display];
        tick_dock_pbar();
    }
}

static PyObject *
cocoa_show_progress_bar_on_dock_icon(PyObject *self UNUSED, PyObject *args) {
    float percent = -100;
    if (!PyArg_ParseTuple(args, "|f", &percent)) return NULL;
    NSDockTile *dockTile = [NSApp dockTile];
    const bool remove_pbar = percent < 0;
    if (!dock_content_view) {
        if (remove_pbar) Py_RETURN_NONE; // nothing to remove, leave the dock tile alone
        dock_content_view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, dockTile.size.width, dockTile.size.height)];
        dock_content_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        dock_image_view = [NSImageView.alloc initWithFrame:dock_content_view.frame];
        dock_image_view.imageScaling = NSImageScaleProportionallyDown;
        dock_image_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [dock_content_view addSubview:dock_image_view];
        dock_pbar = [[RoundedRectangleView alloc] initWithFrame:NSMakeRect(0, 0, dockTile.size.width, dockTile.size.height / 4)];
        dock_pbar.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
        [dock_content_view addSubview:dock_pbar];
    }
    NSImage *icon_image = custom_dock_icon ? custom_dock_icon : NSApp.applicationIconImage;
    if (dock_image_view.image != icon_image) dock_image_view.image = icon_image;
    [dock_content_view setFrameSize:dockTile.size];
    [dock_image_view setFrameSize:dockTile.size];
    if (percent >= 0 && percent <= 100) {
        [dock_pbar setFraction:percent / 100.];
        [dock_pbar setIndeterminate:NO];
    } else if (percent > 100) {
        if (![dock_pbar isIndeterminate]) {
            [dock_pbar setIndeterminate:YES];
            tick_dock_pbar();
        }
    } else [dock_pbar setIndeterminate:NO]; // stops the animation timer, if running
    [dock_pbar setFrameSize:NSMakeSize(dockTile.size.width - 20, 20)];
    [dock_pbar setFrameOrigin:NSMakePoint(10, -2)];
    dock_pbar.hidden = remove_pbar;
    // Re-apply the custom icon in case macOS has reverted it, so that the
    // icon used outside the Dock (cmd+tab, notifications, etc.) is correct
    if (custom_dock_icon != nil && NSApp.applicationIconImage != custom_dock_icon) NSApp.applicationIconImage = custom_dock_icon;
    // On some macOS versions setting the content view to nil causes the Dock
    // to redraw the tile with the bundle icon before the custom icon is
    // restored, causing a flicker. So when there is a custom icon, keep the
    // content view, which draws the custom icon itself, just without the
    // progress bar.
    [dockTile setContentView:(remove_pbar && custom_dock_icon == nil) ? nil : dock_content_view];
    [dockTile display];
    Py_RETURN_NONE;
}
// }}}

// Dock badge {{{

static bool dock_badge_is_set = false;
// The badge for the program status of the windows, see kitty/dock_status.py. The badge of the bell, which goes away
// with the next key press, click or activation, is shown over it while set.
static NSString *dock_status_badge = nil;

static void
show_dock_badge(NSString *bell_badge) {
    NSDockTile *dockTile = [NSApp dockTile];
    NSString *label = bell_badge ? bell_badge : dock_status_badge;
    if (label == dockTile.badgeLabel || [label isEqualToString:dockTile.badgeLabel]) return;
    [dockTile setBadgeLabel:label];
    [dockTile display];
}

void
cocoa_set_dock_badge(const char *label) {
    @autoreleasepool {
        show_dock_badge(label ? @(label) : nil);
        dock_badge_is_set = (label != NULL);
    }
}

static PyObject *
cocoa_set_dock_status_badge(PyObject *self UNUSED, PyObject *label) {
    if (!PyUnicode_Check(label)) { PyErr_SetString(PyExc_TypeError, "label must be a string"); return NULL; }
    const char *text = PyUnicode_AsUTF8(label);
    if (!text) return NULL;
    @autoreleasepool {
        [dock_status_badge release];
        dock_status_badge = text[0] ? [@(text) retain] : nil;
        if (!dock_badge_is_set) show_dock_badge(nil);
    }
    Py_RETURN_NONE;
}

static PyObject *
cocoa_dock_badge_label(PyObject *self UNUSED, PyObject *args UNUSED) {
    // For tests: what the Dock shows
    NSString *label = [NSApp dockTile].badgeLabel;
    return PyUnicode_FromString(label ? label.UTF8String : "");
}

void
cocoa_clear_dock_badge_if_set(void) {
    if (dock_badge_is_set) cocoa_set_dock_badge(NULL);
}

// }}}

static PyObject *
cocoa_assign_keyboard_to_pane(PyObject *self UNUSED, PyObject *a) {
    const unsigned long long target = PyLong_AsUnsignedLongLong(a);
    if (PyErr_Occurred()) return NULL;
    if (!target || !window_for_window_id(target)) return PyUnicode_FromString("Select a terminal pane first.");
    if (!glfwCocoaAssignKeyboardDevice) return PyUnicode_FromString("The Cocoa keyboard device backend is unavailable.");
    const char *error = glfwCocoaAssignKeyboardDevice(target, route_keyboard_participant);
    if (error) return PyUnicode_FromString(error);
    Py_RETURN_NONE;
}

static PyObject *
cocoa_toggle_pair_programming(PyObject *self UNUSED, PyObject *args UNUSED) {
    if (glfwCocoaPairProgrammingEnabled && glfwCocoaSetPairProgrammingEnabled) {
        glfwCocoaSetPairProgrammingEnabled(!glfwCocoaPairProgrammingEnabled());
    }
    Py_RETURN_NONE;
}

static PyObject *
cocoa_is_secure_input_enabled(PyObject *self UNUSED, PyObject *args UNUSED) {
    SecureKeyboardEntryController *k = [SecureKeyboardEntryController sharedInstance];
    return Py_NewRef(k.isDesired ? Py_True : Py_False);
}

static PyObject *
cocoa_get_machine_id(PyObject *self UNUSED, PyObject *args UNUSED) {
    static char ans[1024] = {0};
    static bool done = false;
    if (!done) {
        done = true;
        CFMutableDictionaryRef matching = IOServiceMatching("IOPlatformExpertDevice");
        // Get the matching service
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
        if (service) {
            CFTypeRef uuid = IORegistryEntryCreateCFProperty(service, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
            if (uuid) {
                // Transfer ownership to NSString using ARC __bridge_transfer
                NSString *s = (NSString *)uuid;
                [s getCString:ans maxLength:sizeof(ans) encoding:NSUTF8StringEncoding];
            }
            // Release the I/O object
            IOObjectRelease(service);
        }
    }
    return PyUnicode_FromString(ans);
}

// Keychain {{{
// These never show any UI, such as a prompt to unlock the keychain or to allow kitty to access an item, failing instead.

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
// The legacy file based keychain, which is the one used by default, shows its prompts unless interaction is disallowed with this
// deprecated, process wide, API, which has no replacement.
typedef struct {
    Boolean previous;
    bool is_set;
} KeychainInteraction;

static KeychainInteraction
disallow_keychain_interaction(void) {
    KeychainInteraction ans = {0};
    if (SecKeychainGetUserInteractionAllowed(&ans.previous) == errSecSuccess) ans.is_set = SecKeychainSetUserInteractionAllowed(false) == errSecSuccess;
    return ans;
}

static void
restore_keychain_interaction(KeychainInteraction x) {
    if (x.is_set) SecKeychainSetUserInteractionAllowed(x.previous);
}

static void
set_keychain_query_ui_fail(CFMutableDictionaryRef q) {
    CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
}
#pragma clang diagnostic pop

static CFMutableDictionaryRef
keychain_query(const char *service, const char *account) {
    // account can be NULL to match all items of service
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef s = CFStringCreateWithCString(NULL, service, kCFStringEncodingUTF8);
    CFStringRef a = account ? CFStringCreateWithCString(NULL, account, kCFStringEncodingUTF8) : NULL;
    if (!q || !s || (account && !a)) {
        if (q) CFRelease(q);
        if (s) CFRelease(s);
        if (a) CFRelease(a);
        PyErr_NoMemory();
        return NULL;
    }
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, s);
    CFRelease(s);
    if (a) {
        CFDictionarySetValue(q, kSecAttrAccount, a);
        CFRelease(a);
    }
    return q;
}

static PyObject *
set_keychain_error(OSStatus status, const char *action) {
    @autoreleasepool {
        // The message is copied whole, however long it is
        CFStringRef m = SecCopyErrorMessageString(status, NULL);
        const char *msg = m ? [(NSString *)m UTF8String] : NULL;
        PyErr_Format(PyExc_OSError, "Failed to %s the keychain: %s (error code: %d)", action, msg ? msg : "", (int)status);
        if (m) CFRelease(m);
    }
    return NULL;
}

static PyObject *
cocoa_keychain_store_secret(PyObject *self UNUSED, PyObject *args) {
    const char *service, *account, *label;
    PyObject *secret;
    if (!PyArg_ParseTuple(args, "sssO", &service, &account, &label, &secret)) return NULL;
    const void *data;
    size_t len;
    if (!secret_data(secret, &data, &len)) return NULL;
    CFMutableDictionaryRef q = keychain_query(service, account);
    if (!q) return NULL;
    // Do not copy the secret into memory that is not cleared when freed
    CFDataRef d = CFDataCreateWithBytesNoCopy(NULL, data, (CFIndex)len, kCFAllocatorNull);
    CFStringRef l = CFStringCreateWithCString(NULL, label, kCFStringEncodingUTF8);
    if (!d || !l) {
        CFRelease(q);
        if (d) CFRelease(d);
        if (l) CFRelease(l);
        return PyErr_NoMemory();
    }
    CFDictionarySetValue(q, kSecValueData, d);
    CFDictionarySetValue(q, kSecAttrLabel, l);
    CFRelease(d);
    CFRelease(l);
    KeychainInteraction ki = disallow_keychain_interaction();
    OSStatus status = SecItemAdd(q, NULL);
    restore_keychain_interaction(ki);
    CFRelease(q);
    if (status != errSecSuccess) return set_keychain_error(status, "store an item in");
    Py_RETURN_NONE;
}

static PyObject *
cocoa_keychain_read_secret(PyObject *self UNUSED, PyObject *args) {
    const char *service, *account;
    if (!PyArg_ParseTuple(args, "ss", &service, &account)) return NULL;
    CFMutableDictionaryRef q = keychain_query(service, account);
    if (!q) return NULL;
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    set_keychain_query_ui_fail(q);
    CFTypeRef result = NULL;
    KeychainInteraction ki = disallow_keychain_interaction();
    OSStatus status = SecItemCopyMatching(q, &result);
    restore_keychain_interaction(ki);
    CFRelease(q);
    if (status == errSecItemNotFound) Py_RETURN_NONE;
    if (status != errSecSuccess) return set_keychain_error(status, "read an item from");
    if (!result || CFGetTypeID(result) != CFDataGetTypeID()) {
        if (result) CFRelease(result);
        PyErr_SetString(PyExc_OSError, "The item read from the keychain has no data");
        return NULL;
    }
    PyObject *ans = secret_from_data(CFDataGetBytePtr((CFDataRef)result), (size_t)CFDataGetLength((CFDataRef)result));
    CFRelease(result);
    return ans;
}

static PyObject *
cocoa_keychain_delete(PyObject *self UNUSED, PyObject *args) {
    const char *service, *account;
    if (!PyArg_ParseTuple(args, "ss", &service, &account)) return NULL;
    CFMutableDictionaryRef q = keychain_query(service, account);
    if (!q) return NULL;
    set_keychain_query_ui_fail(q);
    KeychainInteraction ki = disallow_keychain_interaction();
    OSStatus status = SecItemDelete(q);
    restore_keychain_interaction(ki);
    CFRelease(q);
    if (status == errSecItemNotFound) Py_RETURN_FALSE;
    if (status != errSecSuccess) return set_keychain_error(status, "delete an item from");
    Py_RETURN_TRUE;
}
static PyObject *
cocoa_keychain_list_accounts(PyObject *self UNUSED, PyObject *args) {
    const char *service;
    if (!PyArg_ParseTuple(args, "s", &service)) return NULL;
    CFMutableDictionaryRef q = keychain_query(service, NULL);
    if (!q) return NULL;
    // Only the attributes are read, which does not need access to the secret data of the items
    CFDictionarySetValue(q, kSecReturnAttributes, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitAll);
    set_keychain_query_ui_fail(q);
    CFTypeRef result = NULL;
    KeychainInteraction ki = disallow_keychain_interaction();
    OSStatus status = SecItemCopyMatching(q, &result);
    restore_keychain_interaction(ki);
    CFRelease(q);
    if (status == errSecItemNotFound) return PyList_New(0);
    if (status != errSecSuccess) return set_keychain_error(status, "list the items in");
    if (!result || CFGetTypeID(result) != CFArrayGetTypeID()) {
        if (result) CFRelease(result);
        PyErr_SetString(PyExc_OSError, "Listing the items in the keychain did not return a list");
        return NULL;
    }
    PyObject *ans = PyList_New(0);
    CFArrayRef items = (CFArrayRef)result;
    for (CFIndex i = 0; ans && i < CFArrayGetCount(items); i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(items, i);
        if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
        CFTypeRef account = CFDictionaryGetValue((CFDictionaryRef)item, kSecAttrAccount);
        if (!account || CFGetTypeID(account) != CFStringGetTypeID()) continue;
        @autoreleasepool {
            // UTF8String is sized to fit the account name, however long it is
            const char *name = [(NSString *)account UTF8String];
            if (!name) continue;
            RAII_PyObject(a, PyUnicode_FromString(name));
            if (!a || PyList_Append(ans, a) != 0) Py_CLEAR(ans);
        }
    }
    CFRelease(result);
    return ans;
}
// }}}

static PyObject *
cocoa_desktop_magnification(PyObject *unused UNUSED, PyObject *noargs UNUSED) {
    if (!UAZoomEnabled()) return PyFloat_FromDouble(1.);
    // macOS has a public active-state API. Its Zoom preference is a
    // best-effort estimate, so a missing or invalid value leaves the scale alone.
    RAII_CoreFoundation(CFPropertyListRef, factor, CFPreferencesCopyAppValue(
        CFSTR("closeViewZoomFactor"), CFSTR("com.apple.universalaccess")));
    double scale = 1.;
    if (factor && CFGetTypeID(factor) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)factor, kCFNumberDoubleType, &scale);
    return PyFloat_FromDouble(scale);
}

static PyMethodDef module_methods[] = {
    {"cocoa_desktop_magnification", cocoa_desktop_magnification, METH_NOARGS, ""},
    {"cocoa_keychain_list_accounts", (PyCFunction)cocoa_keychain_list_accounts, METH_VARARGS, ""},
    {"cocoa_keychain_store_secret", (PyCFunction)cocoa_keychain_store_secret, METH_VARARGS, ""},
    {"cocoa_keychain_read_secret", (PyCFunction)cocoa_keychain_read_secret, METH_VARARGS, ""},
    {"cocoa_keychain_delete", (PyCFunction)cocoa_keychain_delete, METH_VARARGS, ""},
    {"cocoa_play_system_sound_by_id_async", play_system_sound_by_id_async, METH_O, ""},
    {"cocoa_get_lang", (PyCFunction)cocoa_get_lang, METH_NOARGS, ""},
    {"cocoa_get_machine_id", (PyCFunction)cocoa_get_machine_id, METH_NOARGS, ""},
    {"cocoa_is_secure_input_enabled", (PyCFunction)cocoa_is_secure_input_enabled, METH_NOARGS, ""},
    {"cocoa_assign_keyboard_to_pane", (PyCFunction)cocoa_assign_keyboard_to_pane, METH_O, ""},
    {"cocoa_toggle_pair_programming", (PyCFunction)cocoa_toggle_pair_programming, METH_NOARGS, ""},
    {"cocoa_set_global_shortcut", (PyCFunction)cocoa_set_global_shortcut, METH_VARARGS, ""},
    {"cocoa_set_find_shortcuts_active", (PyCFunction)cocoa_set_find_shortcuts_active, METH_O, ""},
    {"cocoa_send_notification", (PyCFunction)(void (*)(void))cocoa_send_notification, METH_VARARGS | METH_KEYWORDS, ""},
    {"cocoa_remove_delivered_notification", (PyCFunction)cocoa_remove_delivered_notification, METH_O, ""},
    {"cocoa_live_delivered_notifications", (PyCFunction)cocoa_live_delivered_notifications, METH_NOARGS, ""},
    {"cocoa_set_notification_activated_callback", (PyCFunction)set_notification_activated_callback, METH_O, ""},
    {"cocoa_set_url_handler", (PyCFunction)cocoa_set_url_handler, METH_VARARGS, ""},
    {"cocoa_set_app_icon", (PyCFunction)cocoa_set_app_icon, METH_VARARGS, ""},
    {"cocoa_set_dock_icon", (PyCFunction)cocoa_set_dock_icon, METH_VARARGS, ""},
    {"cocoa_show_progress_bar_on_dock_icon", (PyCFunction)cocoa_show_progress_bar_on_dock_icon, METH_VARARGS, ""},
    {"cocoa_set_dock_status_badge", (PyCFunction)cocoa_set_dock_status_badge, METH_O, ""},
    {"cocoa_dock_badge_label", (PyCFunction)cocoa_dock_badge_label, METH_NOARGS, ""},
    {"cocoa_bundle_image_as_png", (PyCFunction)(void (*)(void))bundle_image_as_png, METH_VARARGS | METH_KEYWORDS, ""},
    {NULL, NULL, 0, NULL} /* Sentinel */
};

bool
init_cocoa(PyObject *module) {
    cocoa_clear_global_shortcuts();
    if (PyModule_AddFunctions(module, module_methods) != 0) return false;
    register_at_exit_cleanup_func(COCOA_CLEANUP_FUNC, cleanup);
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidBecomeActiveNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *note UNUSED) { cocoa_set_dock_badge(NULL); }];
    [[[NSWorkspace sharedWorkspace] notificationCenter] addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                                                    object:nil
                                                                     queue:[NSOperationQueue mainQueue]
                                                                usingBlock:^(NSNotification *note) {
        NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
        // LaunchServices activates us before sending the reopen event, so ignore our own activation
        if (!app || app.processIdentifier == getpid()) return;
        NSString *our_id = [[NSBundle mainBundle] bundleIdentifier];
        if (our_id && [app.bundleIdentifier isEqualToString:our_id]) {
            last_other_instance_activation.pid = app.processIdentifier;
            last_other_instance_activation.at = monotonic();
        } else {
            last_other_instance_activation.pid = 0;
        }
    }];
    return true;
}

bool
cocoa_yield_reopen_to_other_instance(void) {
    // When a notification is clicked, macOS delivers the response to the kitty
    // instance that posted it, which brings itself forward. Then usernoted asks
    // LaunchServices to bring the application forward by bundle URL, which
    // picks an arbitrary running instance and sends it a reopen event, stealing
    // focus. Detect that and hand activation back to the posting instance.
    NSAppleEventDescriptor *event = [[NSAppleEventManager sharedAppleEventManager] currentAppleEvent];
    if (!event) return false;
    NSData *token = [[event attributeDescriptorForKeyword:keySenderAuditTokenAttr] data];
    if (!token || token.length != sizeof(audit_token_t)) return false;
    audit_token_t t; memcpy(&t, token.bytes, sizeof(t));
    // proc_name() copies the kernel's process name, which is at most
    // 2 * MAXCOMLEN bytes (pbi_name in struct proc_bsdinfo), so this size
    // comes from the OS and never truncates a name.
    char name[2 * MAXCOMLEN + 1] = {0};
    // val[5] is the pid, see audit_token_to_pid() in libbsm
    if (proc_name((pid_t)t.val[5], name, sizeof(name)) <= 0 || strcmp(name, "usernoted") != 0) return false;
    const monotonic_t now = monotonic(), threshold = s_double_to_monotonic_t(2.0);
    // We received the notification response so this reopen is for us
    if (last_notification_response_at && now - last_notification_response_at < threshold) return false;
    if (!last_other_instance_activation.pid || now - last_other_instance_activation.at > threshold) return false;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:last_other_instance_activation.pid];
    if (!app || app.terminated) return false;
    debug_rendering("Yielding activation to the Silkie instance: %d that owns the clicked notification\n", app.processIdentifier);
    // yieldActivationToApplication was introduced in macOS 14 (Sonoma)
    SEL selector = NSSelectorFromString(@"yieldActivationToApplication:");
    if ([NSApp respondsToSelector:selector]) {
        [NSApp performSelector:selector withObject:app];
        [app activateWithOptions:0];
    } else {
#define NSApplicationActivateIgnoringOtherApps 2
        [app activateWithOptions:NSApplicationActivateIgnoringOtherApps];
#undef NSApplicationActivateIgnoringOtherApps
    }
    return true;
}
