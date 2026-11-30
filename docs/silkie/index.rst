.. meta::
   :description: Silkie is a terminal emulator for macOS and Linux with live upgrades, shared keyboards and mice on macOS, screen reader support, pen input, vector graphics, and HDR.

A terminal for richer interaction.
==================================

.. raw:: html

   <figure class="hero-game">
     <a href="games.html">
       <img src="_static/games/sprint-tug.png" width="1100" height="393"
            alt="Loki and Skaði playing tug with a Silkie hen in Silkie Sprint"
            fetchpriority="high">
     </a>
     <figcaption><a href="games.html">Meet the games for Silkie and kitty.</a></figcaption>
   </figure>

.. container:: hero-lead

   Silkie is a terminal emulator for macOS and Linux, forked from
   `kitty <https://sw.kovidgoyal.net/kitty/>`_. It adds live upgrades, native
   accessibility, pen and touch input, vector graphics, and HDR color.

   Run your shell and terminal applications. Build software that can draw,
   respond to a stylus, and understand the display it is running on.

   .. container:: home-actions

      `Install Silkie <#install>`_
      :doc:`Try the browser demo <browser-demo>`
      :doc:`Read the specifications <developer-guide>`

   .. container:: source-note

      Open source · Main branch: `silkie
      <https://github.com/adamdeprince/silkie/tree/silkie>`_

.. container:: home-demo

   .. include:: _includes/browser-terminal.rst

   .. container:: recent-changes

      .. raw:: html

         <h2 id="recent-changes">Recent changes</h2>

      * :ref:`Upgrade without closing your sessions <live-upgrade>`. Keep shells, SSH connections, pane layouts, and scrollback when Silkie restarts into a compatible build.
      * :ref:`Share a Mac with separate keyboards and mice <share-a-mac-with-multiple-keyboards>`. Assign devices to panes and use independent mouse pointers in full screen.
      * :doc:`Expose editor views to screen readers <accessibility>`. Give VoiceOver and Orca each editor’s focus, caret, selection, and reading order.
      * :doc:`Write upright text vertically <flow-protocol>`. Keep cursor movement, wrapping, and selection aligned with the pane’s writing direction.
      * :doc:`Use native menu actions in terminal apps <application-actions-protocol>`. Applications can handle Find, Undo, Open, Save, and Print, and :doc:`share their selection <selection-protocol>` with the terminal.

.. container:: lineage

   .. rubric:: Specifications and documentation

   .. container:: lineage-silkie

      **03 / Silkie extensions**

      Pen, touch, ink, vectors, color, and timing.
      :doc:`Explore Silkie's additions <reference>`.

   .. container:: lineage-kitty

      **02 / kitty + kitten tools**

      The terminal emulator Silkie forks, with graphics, keyboard protocols,
      and tools called kittens. `Read kitty's docs
      <https://sw.kovidgoyal.net/kitty/>`_ and `kitten docs
      <https://sw.kovidgoyal.net/kitty/kittens_intro/>`_.

   .. container:: lineage-terminal

      **01 / Terminal foundations**

      The text stream and VT/xterm-style control sequences that kitty extends.
      :ref:`Read the underlying references <terminal-foundations>`.

.. _features:

Features
--------

Silkie extends kitty with the desktop features, tools, and terminal protocols
below. Applications can :doc:`query extension support <capabilities-protocol>` at
runtime. Support can depend on the operating system, compositor, display, and
input device. See the `kitty manual <https://sw.kovidgoyal.net/kitty/>`__ for
inherited behavior.

Windows, tabs, and scrollback
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

* **Live upgrades** replace Silkie in place while keeping shells, SSH
  sessions, pane layouts, and scrollback. See :ref:`live-upgrade`.
* **Native tabs, menus, and Settings** use AppKit on macOS and GTK on Linux.
  Open named profiles with their own appearance, shell, directory, and
  environment, and adjust scrollback and contrast from tab settings. See
  `native windows and profiles
  <https://github.com/adamdeprince/silkie/blob/silkie/docs/native-ui.rst>`_.
* **Pane actions** split the focused pane below or to the right while
  preserving its neighbors. Silkie also provides a command to kill an
  unresponsive pane and its foreground process group. See :doc:`window-actions`.
* **Search and scrollback** include native incremental Find with Unicode and
  regular-expression matching, plus unlimited scrollback by default with
  background zstd compression. See :ref:`find-in-terminal` and
  :opt:`scrollback_compression`.

Input and collaboration
~~~~~~~~~~~~~~~~~~~~~~~

* **Pair Programming on macOS** assigns physical keyboards to panes and
  lets applications identify participants. Input Trial identifies and pairs
  devices, and paired mice can focus panes with independent full-screen
  pointers. Applications can identify the participant in keyboard, mouse,
  scroll, gesture, touch, and tablet reports when the input source has an
  assignment. See :ref:`share-a-mac-with-multiple-keyboards`.
* **Tablet and touch input** reports available pressure, tilt, simultaneous
  contacts, and tablet controls. Applications can also use timestamped
  :doc:`scroll deltas <scroll-protocol>`, :doc:`gesture reports <gesture-protocol>`,
  and :doc:`haptic feedback <haptic-protocol>`. See :doc:`tablet-protocol`.
* **Image pointers** let applications use a graphics image as a custom
  pointer with a chosen hotspot. See :doc:`pointer-image-protocol`.
* **Mac keyboard mappings** distinguish number-row keys from keypad keys,
  including keypad Clear, and can request delivery of reserved shortcuts
  with ``--grab-keyboard``. See :doc:`configuration`.

Text and typography
~~~~~~~~~~~~~~~~~~~

* **Font roles** let applications select a family, weight, italic style, and slant
  in terminal text. Silkie defaults to Iosevka Extended and supports regional
  CJK font choices while preserving the grid. See :doc:`font-protocol`.
* **Writing directions** let applications choose separate inline and line
  axes, including upright vertical writing. Cursor movement, wrapping,
  selection, images, and pointer coordinates follow the logical grid. See
  :doc:`flow-protocol`.

Accessibility and application controls
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

* **Pane magnification** lets you pan and zoom without changing the terminal grid.
  Text and vector graphics are redrawn at the chosen scale. See :doc:`accessibility`.
* **Screen reader navigation** exposes panes to VoiceOver and Orca. An
  application can label text and images, link text cells and graphic glyphs
  into a reading order, or expose separate editor views with their own
  focus, caret, selection, and glyph geometry. Users can also review image
  descriptions from the keyboard. See :doc:`accessibility` and :doc:`flow-protocol`.
* **Announcements and speech** let applications send screen reader
  announcements or queue synthesized speech with voice, language, rate, and
  pitch settings. See :doc:`accessibility`.
* **Native Copy, Cut, and Select All** work with selections managed by the
  application, including text drawn as graphics. Applications can also
  handle native Find, Find and Replace, Undo, Redo, Open, Save, and Print.
  See :doc:`selection-protocol` and :doc:`application-actions-protocol`.

Graphics and ink
~~~~~~~~~~~~~~~~

* **Retained vector graphics** support paths, gradients, styled text, text
  measurement, nested clips, and incremental scene edits. Silkie renders
  retained scenes and static SVG at the displayed size. See
  :doc:`vector-protocol` and :ref:`SVG transmission <svg_graphics>`.
* **Terminal-side ink** draws pressure-sensitive strokes as input arrives.
  Programs can accept the strokes into a retained scene. See :doc:`ink-protocol`.
* **Raster image formats** include packed grayscale and RGB565,
  replaceable RGBA palettes, and high-precision gray and color with sRGB,
  linear, PQ, or HLG transfer functions. See :doc:`packed-image-protocol`,
  :doc:`palette-image-protocol`, and :doc:`precision-image-protocol`.
* **Large images** use tiles beyond the GPU texture size, mipmaps when
  scaled down, and no fixed image storage quota. See :doc:`image-tiling`.
* **GPU surface sharing** accepts IOSurface on macOS and DMA-BUF on Linux,
  with zero-copy import where supported. See :doc:`gpu-surface-protocol`.

Color and displays
~~~~~~~~~~~~~~~~~~

* **HDR and wide gamut** support brightness above SDR white, wide-gamut
  text and graphics, and 16-bit-per-channel text colors. Background alpha
  can vary by cell. See :doc:`hdr-protocol`, :doc:`wide-gamut-protocol`,
  :doc:`deep-color-protocol`, and :doc:`cell-alpha-protocol`.
* **E-paper and grayscale** settings follow the display a window is on.
  Silkie can reduce updates and animation on e-paper and use grayscale output.
  Minimum text contrast can also be set per pane. See :doc:`configuration`.
* **Monitor information** reports display size, scale, refresh, color model,
  channel precision, and HDR headroom as available. Programs can subscribe
  to changes. See :doc:`display-protocol`.
* **Spatial display on macOS** adds per-glyph and image depth, red/blue
  stereo, and experimental side-by-side output and XREAL tracking. See
  :doc:`spatial-protocol`.

Application integration
~~~~~~~~~~~~~~~~~~~~~~~

* **Input latency and frame feedback** let applications request lower-latency
  input delivery and track presentation of their own frames. See
  :doc:`latency-protocol` and :doc:`frame-protocol`.
* **Notification return paths** let a click restore the originating pane
  through nested multiplexers. Silkie also handles additional ConEmu OSC 9
  subcommands. See :doc:`notification-routing`.
* **Program status** reports from OSC 7501 can show progress, completion, a
  blocked task, or failure in native tab badges and on the macOS Dock icon.
  See the `program status documentation
  <https://github.com/adamdeprince/silkie/blob/silkie/docs/misc-protocol.rst#reporting-the-status-of-a-program>`_.
* **SSH agent transport** lets Odin Seat or Skiff keep a stable agent socket
  while the provider follows the attached terminal. See :doc:`ssh-agent-protocol`.
* **Protocol discovery and input limits** cover the OSC 777 extensions,
  supported graphics formats, common reset and framing rules, and optional
  size or rendering limits. See :doc:`capabilities-protocol`,
  :doc:`extension-framing`, and :doc:`configuration`.

Configuration and tools
~~~~~~~~~~~~~~~~~~~~~~~

* **Input and monitor inspection** includes the :doc:`show_pointer kitten
  <show-pointer>` for live input reports and a monitor identifier tool for
  matching displays in :doc:`configuration`.
* **Separate configuration** uses ``silkie.conf`` and Silkie-specific
  environment variables, so Silkie can run alongside kitty. See
  :doc:`configuration` and :doc:`environment`.

Games
-------

Play **Presidential**, a political satire and economic simulation, or
**Silkie Loophole**, a raccoon's trick-or-treating adventure in Montpelier.
**Ground Stop** brings every aircraft in America down at Montpelier's
last working airport. **Silkie Sprint** crosses roads and rivers;
**Silkie Scramble** gathers chicks while outwitting garden predators.
All five run in the browser's Linux terminal and support native Silkie
and kitty terminals.

:doc:`Play the games, watch gameplay, and find installation instructions <games>`.

**Gobble Protocol** is a multiplayer Thanksgiving game on one shared farm.
`Play in your browser <https://gobble.goblinreactor.com/>`_ or
`get the terminal game <https://gobble.goblinreactor.com/terminal/>`_.

Install
---------

Binary packages are available from `Homebrew <https://brew.goblinreactor.com/#silkie>`_
for Apple Silicon macOS, and the `APT repository <https://apt.goblinreactor.com/#silkie>`_
for Linux. See :doc:`install` for the supported targets and installation instructions.
To set up package sources and install both Silkie and its Iosevka font::

   curl -fsSL https://silkie.goblinreactor.com/install.sh | bash

The installer asks before adding or changing Goblin Reactor package sources.
It installs unmodified Iosevka with its SIL Open Font License notice.
Silkie uses Iosevka's wider Extended faces by default.

The macOS app is not signed with an Apple Developer ID or notarized by Apple,
so macOS would refuse to open it as downloaded. On macOS the install script
and the Homebrew cask clear the quarantine flag from ``silkie.app`` after
installing it, so Silkie opens normally. If macOS still blocks it, approve
Silkie in System Settings > Privacy & Security, or run
``xattr -dr com.apple.quarantine /Applications/silkie.app``.

To build from source, use the ``silkie`` branch. You will need Git, a C compiler, and
Go; Linux also needs the system libraries listed in the
:doc:`installation guide <install>`. The build script downloads the remaining
build dependencies.

.. include:: _includes/source-build.rst

Launch the installed application with ``silkie`` and use ``silkie-kitten`` for
its companion tools. The source build above runs directly from the checkout.
Upstream kitty packages install upstream
kitty; use the Silkie packages or source above to get these additions.

.. container:: home-actions

   :doc:`Installation details <install>`
   :doc:`Configure Silkie <configuration>`

Documentation
---------------

Silkie's specifications describe the additions. Read them alongside the
upstream references to understand the terminal as a whole.

Find the specifications
~~~~~~~~~~~~~~~~~~~~~~~~

The developer guide brings together terminal standards, kitty and kitten
manuals, Silkie's extension specifications, and links to the source.

:doc:`Developer guide <developer-guide>`

Use the extension reference
~~~~~~~~~~~~~~~~~~~~~~~~~~~

Find escape sequences, fields, units, replies, and platform limits.
Start with capability discovery and shared framing, then choose a protocol.

:doc:`All Silkie specifications <reference>` ·
:doc:`Capability discovery <capabilities-protocol>`

Follow the upstream manuals
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

kitty documents inherited terminal behavior. Its kittens are tools and plugins
that use and extend kitty, such as image display, SSH integration, and remote control.

`kitty manual <https://sw.kovidgoyal.net/kitty/>`_ ·
`Kitten tools <https://sw.kovidgoyal.net/kitty/kittens_intro/>`_ ·
`kitty protocols <https://sw.kovidgoyal.net/kitty/protocol-extensions/>`_

.. toctree::
   :hidden:
   :maxdepth: 2

   install
   games
   browser-demo
   browser-ssh
   developer-guide
   reference
