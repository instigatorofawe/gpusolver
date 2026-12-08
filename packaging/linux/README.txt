iSolver (gpusolver) — Linux Relocatable Package
===============================================

Contents
--------
  bin/isolver-gui                  Slint desktop GUI
  bin/isolver                      Command-line solver (check, solve, info, pio)
  share/isolver/templates/*.ispot  Bundled example spot templates
  share/applications/isolver.desktop  Desktop entry template
  LICENSE.md                       PolyForm Noncommercial License 1.0.0
  THIRD_PARTY_NOTICES.txt          Full third-party component license texts
  THIRD_PARTY_NOTICES_RUST.txt     Transitive Rust crate notices (when generated)

Quick start
-----------
Extract this archive anywhere and run directly from the extracted directory:

  ./bin/isolver-gui
  ./bin/isolver --help

Both binaries use $ORIGIN-relative RPATH and locate bundled templates relative
to the executable (../share/isolver/templates), so the extracted directory can
be moved anywhere.

Optional desktop integration (per-user)
---------------------------------------
share/applications/isolver.desktop defaults to `Exec=isolver-gui %U` (which
only works if `bin/` is already on PATH). Run the commands below from inside
the extracted package directory to install a working desktop launcher pointing
directly at this copy (no application icon is bundled yet, so `Icon=` is
omitted for now):

  DIR="$(pwd)"
  mkdir -p ~/.local/share/applications
  awk -v bin="$DIR/bin/isolver-gui" \
    '/^Exec=isolver-gui/{sub(/^Exec=isolver-gui/, "Exec=\"" bin "\"")} 1' \
    share/applications/isolver.desktop > ~/.local/share/applications/isolver.desktop
  update-desktop-database ~/.local/share/applications 2>/dev/null || true

The entry also registers iSolver for isolver:// links (favorites' Copy Link,
Library ▸ Copy Link). To make it the handler for them:

  xdg-mime default isolver.desktop x-scheme-handler/isolver

A link opens a new iSolver process (there is no single-instance hand-off on
Linux yet), which then opens the linked solution.

Optionally, also symlink the binaries onto PATH (~/.local/bin):

  mkdir -p ~/.local/bin
  ln -sf "$DIR/bin/isolver-gui" ~/.local/bin/isolver-gui
  ln -sf "$DIR/bin/isolver"     ~/.local/bin/isolver

Runtime library requirements
----------------------------
Standard Linux release packages are CPU-only (built without CUDA) unless
explicitly labeled as a CUDA build.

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

On Debian / Ubuntu 24.04:

  sudo apt-get install -y libfontconfig1 libfreetype6 libxkbcommon0 \
    libxkbcommon-x11-0 libx11-xcb1 libxcursor1 libxrandr2 libxi6 \
    libxcb-shape0 libxcb-xfixes0 libgl1 libegl1 fonts-dejavu-core

CUDA builds (GPUSOLVER_ENABLE_CUDA=ON)
--------------------------------------
If you build or receive a CUDA-enabled package, note that CUDA::cudart
(libcudart.so) is linked dynamically and is NOT bundled in this archive.
Without a matching NVIDIA CUDA Toolkit runtime (`libcudart.so` on the system
shared-library search path / LD_LIBRARY_PATH), the binary will fail to start.
Once `libcudart.so` is present, a compatible NVIDIA driver is required to run
on the GPU (if `libcudart.so` is present without an NVIDIA GPU/driver, the
hybrid backend falls back to cpu).

CPU portability
---------------
Release packages are built with -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto:
  - Linux x86-64: -march=x86-64-v3 (AVX2 + FMA; avoids host-only AVX-512)
  - Linux arm64:  -march=armv8.2-a
Local developer builds default to -DGPUSOLVER_NATIVE=ON (tuned for the build host).

License
-------
Required Notice: Copyright 2026 Ran Liu (https://github.com/instigatorofawe/gpusolver)
Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE.md).
See THIRD_PARTY_NOTICES.txt (and THIRD_PARTY_NOTICES_RUST.txt) for full
third-party license texts and notices.
