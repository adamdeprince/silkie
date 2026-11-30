Writing direction and reading order
===================================

A pane has two writing directions. The inline direction advances one logical
column. The line direction advances one logical row. Programs choose both with
OSC 777. Glyphs and images stay upright.

Set :opt:`text_flow` in ``silkie.conf``, for example ``text_flow down left``.
Programs can override it for the duration of an interaction.

For example, this shell command writes two columns of Chinese. The first
starts at the top right. The second appears immediately to its left::

    printf '\033]777;flow;v=1:op=set:inline=down:line=left\033\\\033[H春夏\r\n秋冬'

The logical home position is row 1, column 1. Changing direction keeps the
cursor with the content, so the example explicitly homes the cursor. At the
last logical line, another line feed scrolls the contents toward the first
line. Scrollback retains the logical lines. Switching between horizontal and
vertical writing reflows the pane to its new dimensions.

.. list-table::
   :header-rows: 1

   * - Inline
     - Next line
     - Home
     - Old lines scroll off
   * - right
     - down
     - top left
     - top
   * - left
     - down
     - top right
     - top
   * - right
     - up
     - bottom left
     - bottom
   * - left
     - up
     - bottom right
     - bottom
   * - down
     - right
     - top left
     - left
   * - up
     - right
     - bottom left
     - left
   * - down
     - left
     - top right
     - right
   * - up
     - left
     - bottom right
     - right

Coordinates
-----------

Cursor addressing, wrapping, margins, selection, image placements and mouse
cell reports use the logical grid. A carriage return goes to its first
column. Programs can query the dimensions with CSI 18 t or the PTY window
size. Wide characters still occupy two inline cells. A placement's columns
span the inline axis and its rows span the line axis. Image source rectangles
use the original image's pixel coordinates.

Pane-relative pixel positions in mouse, scroll, gesture, tablet tool and
direct-touch reports use the writing axes. Device-surface coordinates,
including indirect touch positions, describe the hardware. A captured
contact is cancelled in its old coordinates before the axes change.

Reading order
-------------

An application can direct screen reader navigation independently of writing
direction. Set the direction **before** writing the character whose successor
it describes. For example, write a label above its value and have the reader
continue down from the last character of the label::

    printf '\033]777;flow;v=1:op=reading:next=down\033\\X'
    printf '\033]777;flow;v=1:op=reading:next=auto\033\\'

The hint stays active for subsequent writes. Each character retains its hint
through scrolling and reflow. Overwriting the character replaces its hint.
Use ``right``, ``left``, ``down``, or ``up`` for a physical direction and
``auto`` for ordinary logical order.

Use ``next=end`` before writing the last character to include it and end
the pane’s accessible text there. For example, the following displays
``Done. Extra`` and exposes ``Done.`` to the screen reader::

    printf 'Done\033]777;flow;v=1:op=reading:next=end\033\\.'
    printf '\033]777;flow;v=1:op=reading:next=auto\033\\ Extra'

The reader starts at chain heads in logical order, then visits any remaining
cycles. A link to a blank or past the viewport edge ends that chain. The
reader tracks every character position it has emitted during this read.
If a link points to any of those positions, reading stops immediately,
before repeating the character or starting another chain. Direct speech
requests continue to speak the supplied string.

Protocol
--------

Discover support through the entry ``flow.1`` in :doc:`capabilities-protocol`.
Frames follow :doc:`extension-framing`. The default is ``inline=right``,
``line=down``, ``next=auto``.

* ``op=set:inline=DIRECTION:line=DIRECTION`` sets both writing axes. They
  must be perpendicular.
* ``op=reading:next=TARGET`` sets the successor for each subsequent write.
* ``op=link:x=X:y=Y:next=TARGET`` sets the successor on an existing leading cell.
  Both operations accept the same target forms and can be mixed in one chain.
* ``op=query:id=N`` returns the current settings. Each setter also accepts
  an optional request ID and replies with the resulting settings.

A state reply has the following form::

    <OSC> 777 ; flow ; v=1:op=state:id=42:inline=down:line=left:next=auto <ST>

A hard reset, the shared extension reset, or a shell integration prompt mark
restores the configured writing directions and automatic reading order. Existing characters retain their individual reading
hints until overwritten or erased.

Addressing the next glyph
-------------------------

Write a native character and then attach a successor directly to its leading
cell with ``op=link``. The source and absolute target are zero-based logical
pane columns and rows.
This one-shot operation leaves the cursor and active writing hint alone.

.. code-block:: sh

    printf '\033]777;flow;v=1:op=link:x=9:y=1:next=absolute:next_x=2:next_y=5:break=1\033\\'

Use ``next=relative`` for a signed physical displacement in cells, with
positive x to the right and positive y down. For both operations,
``next=relative:next_x=-1:next_y=0`` is exactly ``next=left``, in every
pane orientation. Both forms step past the source glyph's continuation cells.
Longer displacements are measured from the leading cell. A relative target
travels with the source when it scrolls. For example::

    printf '\033]777;flow;v=1:op=reading:next=relative:next_x=-1:next_y=0\033\\A'
    printf '\033]777;flow;v=1:op=reading:next=absolute:next_x=4:next_y=2\033\\B'
    printf '\033]777;flow;v=1:op=reading:next=auto\033\\'

A state reply includes the active target and its optional line break.
Unit displacements are reported by direction name. An absolute address
refers to the current screen grid. The optional ``break=1`` inserts a line
separator before the target in accessible text. Omit it for a soft wrap.
A target can be a wide character's continuation or a cell containing graphic
glyphs. Overwriting the source replaces its link. Missing or off-screen
targets end the chain. A link to a previously visited glyph ends the read.
