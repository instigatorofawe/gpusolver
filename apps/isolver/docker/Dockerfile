# Linux build / run image for the Slint GUI (iSolver), derived from the project's dev image
# (clang 18, cmake, python3-jsonschema). Adds what Slint's C++ API needs to build (Rust via rustup,
# fontconfig, xkbcommon, pkg-config, ninja) and to run under a virtual X server (Xvfb, Mesa's software
# OpenGL for the FemtoVG renderer, the X11 client libraries winit loads at run time).
#
#   docker build -t gpusolver-gui:24.04 apps/isolver/docker
#   docker run --rm -v "$PWD":/src:ro gpusolver-gui:24.04 bash -lc '...'
FROM gpusolver-dev:24.04

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      curl pkg-config ninja-build libfontconfig1-dev libfreetype-dev libxkbcommon-dev \
      libxkbcommon-x11-0 libx11-xcb1 libxcursor1 libxrandr2 libxi6 libxcb-shape0 libxcb-xfixes0 \
      libgl1 libegl1 libgl1-mesa-dri libglx-mesa0 xvfb xauth x11-utils fontconfig fonts-dejavu-core \
 && rm -rf /var/lib/apt/lists/*

ENV RUSTUP_HOME=/opt/rust CARGO_HOME=/opt/cargo PATH=/opt/cargo/bin:$PATH
RUN curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable \
 && rustc --version && cargo --version
