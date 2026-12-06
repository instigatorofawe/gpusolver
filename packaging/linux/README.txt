iSolver (gpusolver) — Linux Relocatable Package
===============================================

Contents
--------
  bin/isolver-gui                  Slint desktop GUI
  bin/isolver                      Command-line solver (check, solve, info, pio)
  share/isolver/templates/*.ispot  Bundled example spot templates
  share/applications/isolver.desktop  Desktop entry file
  LICENSE.md                       PolyForm Noncommercial License 1.0.0
  THIRD_PARTY_NOTICES.txt          Third-party component licenses and notices

Quick start
-----------
Extract this archive anywhere and run directly from the extracted directory:

  ./bin/isolver-gui
  ./bin/isolver --help

Both binaries use $ORIGIN-relative RPATH and locate bundled templates relative
to the executable (../share/isolver/templates), so the extracted directory can
be moved anywhere.

Optional desktop integration (per-user):

  mkdir -p ~/.local/share/applications
  sed "s|^Exec=isolver-gui|Exec=$(pwd)/bin/isolver-gui|" \
    share/applications/isolver.desktop > ~/.local/share/applications/isolver.desktop

Runtime library requirements
----------------------------
Slint, OMPEval, Eigen, and zstd are linked statically into the binaries.
The GUI requires standard desktop system libraries at runtime:

  - fontconfig and freetype (libfontconfig1, libfreetype6) + a sans/monospace font
  - xkbcommon (libxkbcommon0, libxkbcommon-x11-0)
  - X11 / XCB client libraries (libx11-xcb1, libxcursor1, libxrandr2, libxi6,
    libxcb-shape0, libxcb-xfixes0) or a Wayland compositor
  - OpenGL / EGL (libgl1, libegl1, e.g. Mesa or proprietary GPU driver);
    Slint falls back to its built-in software renderer if GL is unavailable
  - Optional: zenity or kdialog for native Open/Save file dialogs (otherwise
    iSolver falls back to its built-in file path dialog)
  - If built with CUDA support (GPUSOLVER_ENABLE_CUDA=ON): an NVIDIA driver
    compatible with the CUDA toolkit used to build the package (without a GPU
    or driver, hybrid falls back to cpu automatically)

On Debian / Ubuntu 24.04:

  sudo apt-get install -y libfontconfig1 libfreetype6 libxkbcommon0 \
    libxkbcommon-x11-0 libx11-xcb1 libxcursor1 libxrandr2 libxi6 \
    libxcb-shape0 libxcb-xfixes0 libgl1 libegl1 fonts-dejavu-core

Note on CPU portability
-----------------------
Packages built with -DGPUSOLVER_NATIVE=ON (the local build default) target the
build host's CPU instruction set. For packages shared across different CPUs,
configure with -DGPUSOLVER_NATIVE=OFF (on x86-64, -DCMAKE_CXX_FLAGS="-march=x86-64-v3"
for AVX2 + FMA).

License
-------
Required Notice: Copyright 2026 Ran Liu (https://github.com/instigatorofawe/gpusolver)
Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE.md).
See THIRD_PARTY_NOTICES.txt for third-party component notices.
