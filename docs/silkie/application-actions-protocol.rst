Application commands
====================

Silkie advertises ``actions.1`` through :doc:`capabilities-protocol`. A
terminal application can receive named commands from the **File** and **Edit**
menus and from keyboard shortcuts. The application supplies the command's
behavior. This protocol uses :doc:`extension-framing`.

Subscriptions
-------------

Send ``OSC 777 ; actions ; v=1:op=mode:find=1:find-next=1:find-previous=1 ST``
to subscribe to three commands. Each command has its own field. A value of
``1`` enables the command. A value of ``0`` disables it. Omitted fields keep
their values. All fields start at ``0``. Silkie replies with ``op=mode``
and the state of every supported command. Sending ``op=mode`` without any
command fields queries the current state.

When the user invokes a subscribed command, Silkie sends
``OSC 777 ; actions ; v=1:op=event:action=<name>:t=<ms> ST`` to the focused
pane. ``t`` is the time Silkie received the command in monotonic milliseconds.

.. list-table::
   :header-rows: 1

   * - Name
     - Command
   * - ``find``
     - Open the application's Find interface.
   * - ``find-next``
     - Move to the next match.
   * - ``find-previous``
     - Move to the previous match.
   * - ``find-selection``
     - Use the application's current selection as its search query.
   * - ``find-replace``
     - Open the application's Find and Replace interface.
   * - ``undo``
     - Undo the previous edit.
   * - ``redo``
     - Redo an edit.
   * - ``open``
     - Open a document or another item the application supports.
   * - ``save``
     - Save the current document.
   * - ``save-as``
     - Save the current document under another name.
   * - ``print``
     - Print the current document through the application.

An event carries the command name and timestamp. The application owns its
search state, selection, edit history, and any dialogs or file paths.

Subscriptions are per pane and work in either screen buffer. Silkie clears
them on screen-buffer switches, terminal and extension resets, and shell
prompt reports. Subscribe after entering the intended buffer. Clear the
subscriptions before suspending or exiting an application that stays in it.

Menus and bindings
------------------

Silkie's existing Find, Find Next, Find Previous, and Use Selection for Find
commands fall back to searching terminal output when the application has not
subscribed. The ``find_keys_to_terminal`` setting still controls raw key
delivery for the default Find shortcuts. A ``find`` binding with an explicit
query searches terminal output for that query.

The other commands are available from the macOS menu bar and the Linux GTK
menu bar when the focused application subscribes. On macOS, Open, Save,
Save As, Print, Undo, and Redo use the usual Command-key shortcuts. Find and
Replace can be chosen from the menu or bound to a key. Native text editing
in the terminal's own controls follows the toolkit's behavior.

Use ``application_action <name>`` to bind any command directly on either
platform. When the application has not subscribed, the binding passes the
key through as ordinary input. This example assigns a shortcut in
``silkie.conf``.

.. code-block:: text

    map kitty_mod+r application_action find-replace

For Cut and Select All, see :doc:`selection-protocol`.
