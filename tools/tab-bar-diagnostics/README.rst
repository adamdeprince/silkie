macOS tab bar diagnostics
=========================

The watcher records the latest left click, focus gain and loss, resize,
occlusion change, and full-screen entry and exit in memory. The shortcut
copies the incident description and a snapshot of the current Silkie process
to the system clipboard. It runs inside the focused terminal so opening a
diagnostic window cannot change the focus being measured.

To install from this directory with the standard Silkie config location, run

.. code-block:: sh

    cp tab_bar_diagnostics.py ~/.config/silkie/
    clang -fobjc-arc -dynamiclib -framework AppKit -framework CoreGraphics \
        tab_bar_diagnostics.m -o tab_bar_diagnostics.dylib
    install -m 755 tab_bar_diagnostics.dylib ~/.config/silkie/tab_bar_diagnostics.dylib

Add these lines to silkie.conf and reload the configuration.

.. code-block:: conf

    watcher tab_bar_diagnostics.py
    map ctrl+alt+cmd+t kitten tab_bar_diagnostics.py

When the bar vanishes, press Control+Option+Command+T before clicking elsewhere.
Paste the clipboard text into the issue or conversation investigating the bug.
