Window actions
===============

.. _split-a-pane-vertically:

Split a pane
------------

**Shell → Split Pane Horizontally** opens a pane below the active pane.
**Shell → Split Pane Vertically** opens one to its right. You can mix
directions in the same tab. Each split divides the active pane, so splitting
the bottom pane vertically leaves the top pane spanning the tab.

Silkie switches to the splits layout when needed and carries over the
arrangement of the existing tiled panes. On macOS, **Cmd-Return** splits
horizontally by default. You can bind either action in ``silkie.conf``::

    map ctrl+alt+shift+d split_pane_horizontally
    map ctrl+shift+d split_pane_vertically

For inherited layout behavior, see `kitty's layouts documentation
<https://sw.kovidgoyal.net/kitty/layouts/>`_.

.. _live-upgrade:

Upgrade a running Silkie instance
---------------------------------

Install a compatible Silkie build, then run this from a pane in the instance
you want to upgrade, with remote control enabled::

    silkie @ action live_upgrade

Silkie loads the executable at its launcher's current path. To use a different
build, supply its executable path as part of the action::

    silkie @ action 'live_upgrade "/path/to/Silkie.app/Contents/MacOS/silkie"'

You can also bind the action in ``silkie.conf`` and use it with remote control
disabled::

    map ctrl+shift+f12 live_upgrade

The process keeps its PID and PTY connections. Running shells, SSH sessions,
and full-screen applications stay connected as Silkie recreates its desktop
windows. Tabs, splits, both screen buffers, and scrollback are restored. The
replacement build must support the same checkpoint format. Silkie keeps the
current instance running if it cannot prepare the handoff or execute the new
binary. Clear displayed terminal graphics and finish pending interactive
operations before upgrading.

For remote-control setup, see
`kitty's remote control manual <https://sw.kovidgoyal.net/kitty/remote-control/>`_.

.. _keyboard-sharing:
.. _share-a-mac-with-multiple-keyboards:

Pair Programming on macOS
-------------------------

Pair Programming is off when Silkie starts. Choose **Shell → Pair
Programming** to turn it on. The checkmark shows whether the mode is on.

1. Click the pane for the first person. Choose **Shell → Assign Keyboard to
   Pane…**, then press Space on their keyboard. Silkie consumes that key to
   make the assignment. macOS may ask you to grant **Input Monitoring** in
   **System Settings → Privacy & Security**.
2. Select the receiving pane for the second person and repeat the assignment
   with their keyboard. You can select the same pane or another visible pane,
   including one in another Silkie window.
3. To change focus for an enrolled keyboard, click the destination pane and
   open **Shell**. Entries such as **Keyboard 1 Focus** show a checkmark
   for keyboards assigned to that pane. Check an entry to move its keyboard
   to the selected pane. Uncheck it to clear focus and keep the keyboard
   enrolled. You can check several keyboards for the same pane.
4. Uncheck **Shell → Pair Programming** to clear all assignments and restore
   ordinary keyboard focus.

Each enrolled keyboard keeps its pane assignment, modifiers, and repeat state.
Clicking another pane with the shared pointer leaves those assignments in place.
Keyboard capture begins when you use **Assign Keyboard to Pane…** or click a
pane with a paired full-screen pointer.
While assigning or using assigned keyboards, input to Silkie's terminal panes
comes from the enrolled keyboards. Typing pauses for hidden panes and while a
native text field or another app has focus. Secure Keyboard Entry suspends
capture. A keyboard with its focus cleared stays muted in terminal panes
until you give it focus again or turn off Pair Programming. Closing a pane
clears focus for its keyboards. Disconnecting a keyboard removes its menu
entry.

Runrist uses the first keyboard for its usual commands and prompts. Additional
keyboards in that pane edit the visible document with their own carets and
selections. Guests can type, delete, move with the arrow keys, and select with
Shift and the arrow keys. Each person can use the full editor by opening a
separate Runrist pane. Silkie uses the active macOS keyboard layout for shared
typing. The shared input path supports layout dead keys, with input methods
such as IMEs available through ordinary keyboard focus.

Runrist is ready to receive participant input when you turn on Pair Programming
in Silkie. The Shell menu controls the session for all panes.

Input Trial and full-screen pointers
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

With Pair Programming on, open **Shell → Input Trial…** or press
**Control-Option-Shift-I**. Press keys, move or click a mouse, or use a
tablet pen. The panel shows the latest active device, highlights held keys
on a keyboard diagram, and displays mouse motion, mouse buttons, and pen
position and pressure.

Use either device picker with any mouse. On any keyboard, use **Left** and
**Right** to choose a keyboard and **Up** and **Down** to choose a mouse.
Choose **Pair** or press **Return** to match them. If the keyboard already
has a mouse, the two mice exchange assignments. Choose **Unpair** or press
**Delete** to clear the selected mouse's assignment. **Escape** closes the
panel.

Select a device and check **Unused keyboard** or **Unused mouse** to exclude
it from matching. **Option-K** and **Option-M** toggle these checkboxes.
Marking a device unused clears its match and, for a keyboard, its pane focus.
Clear the checkbox to make the device available for a new match. Both devices
still respond in Input Trial. The panel shows how many keyboards and mice
still need a match and confirms when every device in use has one.

Silkie uses the shared macOS pointer in windowed mode and while Input Trial
is open. In full-screen Pair Programming, each relative HID mouse in use has
its own pointer in the focused Silkie window. If no such mouse is in use,
Silkie keeps the shared pointer. Clicking a pane with a paired pointer sets
that keyboard's focus to the pane. The legacy terminal mouse protocol carries one
stream of mouse events, so the mouse holding a button owns its drag while the
other pointers can still move. Tablet pens use their existing tablet input path.

Keyboard participant reports
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

With the ``keyboard-participants.1`` capability, a terminal program can
subscribe to tagged input for its pane. It can read or set that subscription using
``OSC 777;keyboard-participants;v=1:op=mode ST`` with an optional
``:mode=0`` or ``:mode=1``. The terminal replies with the subscription state.
A query with ``op=query:id=N`` returns ``op=cap:id=N:caps=1:mode=M:mouse=1``
on macOS.

Subscribing to reports registers the program to receive input from keyboards
the user assigns through Pair Programming. It sends ``op=reset`` followed by
``op=join:participant=N``
for the keyboards already assigned to the pane. A participant keeps the same
session-local ID when reassigned, with ``op=leave`` sent to the old pane and
``op=join`` to the new pane. These reports carry no hardware identifiers.
An event uses ``op=key:participant=N:data=BASE64``. The payload is one
complete `kitty keyboard report <https://sw.kovidgoyal.net/kitty/keyboard-protocol/>`_
with event type, alternate keys, and associated text when available.

To receive paired mice as well, set ``op=mode:mode=1:mouse=1``. A capability
reply with ``mouse=1`` advertises support. Each paired mouse sends
``op=mouse:participant=N:px=X:py=Y:code=C:press=P:buttons=B:steps=S``.
Coordinates are zero-based pane-local pixels. The code uses SGR button,
motion, wheel and modifier bits. Press is zero on release. Buttons is the
held-button mask (left, right, middle in bits 0, 1, 2). Steps counts wheel
detents and is one otherwise. Each mouse keeps its own drag target.
A paired left press assigns its keyboard before the mouse report.

To assign a tablet, bring its pen into proximity in Input Trial, select a
keyboard and click **Pair tablet**. The same control clears the assignment.
Tablet-pointer, touch, scroll and gesture reports can carry an optional
``participant=N`` when the input source supplies an assignment.

Without reporting, each pane receives the ordinary terminal input it requested.
The regular terminal focus reports continue to reflect window and pane focus.
Use the participant reports to track the users assigned to a shared pane.
See :doc:`extension-framing` for transport and reset rules.

Kill an unresponsive window
---------------------------

Silkie adds the ``kill_window`` action. It sends ``SIGKILL`` to the foreground
process group and to the shell, then closes the active terminal window. Use it
when a program no longer responds; the killed programs cannot save their state.

To bind the action in ``silkie.conf``::

    map kitty_mod+k kill_window

On macOS, the Shell menu also provides **Kill Window**. For the mapping syntax
and inherited actions, see `kitty's keyboard mapping documentation
<https://sw.kovidgoyal.net/kitty/mapping/>`_.
