Application selection protocol
==============================

Silkie advertises ``selection.1`` in :doc:`capabilities-protocol`. An
alternate-screen application that handles mouse selection can publish its
selected text for Silkie's usual Copy shortcut and menu. This also works
when the application draws text using graphics. Applications can also
subscribe to Cut and Select All in either screen buffer. The protocol uses
:doc:`extension-framing`.

Publishing a selection
----------------------

* ``OSC 777 ; selection ; v=1:op=set:text=<base64> ST`` replaces the current
  selection with the supplied UTF-8 text in RFC 4648 base64. A successful
  update replaces any previous terminal-cell selection. It leaves the
  system clipboard alone until the user invokes Copy.
* ``OSC 777 ; selection ; v=1:op=clear ST`` discards the application text.
* ``OSC 777 ; selection ; v=1:op=screen:x=<column>:y=<row>:end_x=<column>:end_y=<row> ST``
  selects actual terminal cells. Coordinates are one-based, endpoints
  are inclusive, and the range may run in either direction.

Silkie discards application text when a native selection starts, when the
screen resets, or when the active screen buffer changes. Invalid requests
leave the previous selection available. The shared escape-size setting,
when configured, applies to these frames.

Cut and Select All events
-------------------------

Send ``OSC 777 ; selection ; v=1:op=mode:cut=1:select-all=1 ST`` to
enable both events. Set either field to ``0`` to disable its event. Omitted
fields keep their current value. Both events start disabled. Silkie replies
with ``OSC 777 ; selection ; v=1:op=mode:cut=<0|1>:select-all=<0|1> ST``
to report the current state. To query it, send ``op=mode`` with neither field.

When the user invokes a subscribed action, Silkie sends one event to the
application in the focused pane.

* Cut sends ``OSC 777 ; selection ; v=1:op=event:action=cut:t=<ms> ST``.
* Select All sends ``OSC 777 ; selection ; v=1:op=event:action=select-all:t=<ms> ST``.

The ``t`` field is the time Silkie received the action in monotonic milliseconds.

The application handles the edit and updates its selection. For Cut, it can
write the cut text subject to the user's clipboard permissions. See
`kitty's clipboard protocol <https://sw.kovidgoyal.net/kitty/clipboard/>`_.

On macOS, these events are available from the **Edit** menu and its usual
:kbd:`Cmd+X` and :kbd:`Cmd+A` shortcuts. Native text fields handle their own
editing actions. With the terminal focused, unsubscribed shortcuts pass
through as ordinary keys. The same events are available through the
``cut_to_clipboard`` and ``select_all`` mapping actions on all platforms.
These example bindings go in ``silkie.conf``.

.. code-block:: text

    map ctrl+shift+x cut_to_clipboard
    map ctrl+shift+a select_all

Subscribe after entering the screen buffer you intend to use. Silkie clears
both subscriptions when the buffer changes, the terminal or its extensions
reset, or the shell reports a new prompt. Clear subscriptions before exiting
an application that stays in the current buffer.
