#!/usr/bin/env bash
# Generate THIRD_PARTY_NOTICES_RUST.txt for the transitive Rust crates statically linked
# into isolver-gui / iSolver.app through Slint (libslint_cpp.a), using cargo-about (MIT/Apache-2.0).
#
# Usage:
#   tools/packaging/rust_notices.sh <build_dir> [output_file]
#
# Defaults:
#   output_file = <build_dir>/THIRD_PARTY_NOTICES_RUST.txt
#
# If `cargo-about` is not already on PATH, this script downloads a pinned, SHA-256-verified
# prebuilt release binary of cargo-about into <build_dir>/.tools/cargo-about (or falls back
# to `cargo install --locked cargo-about` on unsupported host triples). Set
# CARGO_ABOUT_OFFLINE=1 to skip downloading and exit non-zero when cargo-about is absent.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${1:-}"
if [[ -z "$BUILD_DIR" ]]; then
  echo "usage: $0 <build_dir> [output_file]" >&2
  exit 2
fi
OUT_FILE="${2:-$BUILD_DIR/THIRD_PARTY_NOTICES_RUST.txt}"

MANIFEST="$BUILD_DIR/_deps/slint-src/api/cpp/Cargo.toml"
if [[ ! -f "$MANIFEST" ]]; then
  echo "rust_notices.sh: Slint Cargo.toml not found at $MANIFEST (configure with -DGPUSOLVER_BUILD_GUI=ON first)" >&2
  exit 1
fi

CARGO_ABOUT_VERSION="${CARGO_ABOUT_VERSION:-0.9.3}"
TOOL_DIR="${CARGO_ABOUT_CACHE_DIR:-$BUILD_DIR/.tools/cargo-about-${CARGO_ABOUT_VERSION}}"

sha256_check() {
  local expected="$1" file="$2"
  local actual
  if command -v shasum >/dev/null 2>&1; then
    actual="$(shasum -a 256 "$file" | awk '{print $1}')"
  elif command -v sha256sum >/dev/null 2>&1; then
    actual="$(sha256sum "$file" | awk '{print $1}')"
  else
    echo "rust_notices.sh: neither shasum nor sha256sum found" >&2
    return 1
  fi
  if [[ "$actual" != "$expected" ]]; then
    echo "rust_notices.sh: SHA-256 mismatch for $file (expected $expected, got $actual)" >&2
    return 1
  fi
}

find_or_fetch_cargo_about() {
  if command -v cargo-about >/dev/null 2>&1; then
    command -v cargo-about
    return 0
  fi
  if [[ -x "$TOOL_DIR/cargo-about" ]]; then
    echo "$TOOL_DIR/cargo-about"
    return 0
  fi
  if [[ "${CARGO_ABOUT_OFFLINE:-0}" == "1" ]]; then
    echo "rust_notices.sh: cargo-about not found and CARGO_ABOUT_OFFLINE=1" >&2
    return 1
  fi

  local os arch target sha
  os="$(uname -s)"
  arch="$(uname -m)"
  target=""
  sha=""
  if [[ "$CARGO_ABOUT_VERSION" == "0.9.3" ]]; then
    case "${os}:${arch}" in
      Darwin:arm64|Darwin:aarch64)
        target="aarch64-apple-darwin"
        sha="45520df8680978a6e7c4023ace0e3f311c73efc208cd68e5a7f4ed4822fa0349"
        ;;
      Linux:x86_64|Linux:amd64)
        target="x86_64-unknown-linux-musl"
        sha="3ad1e94ea1e63d69d1961f4fb15ccbbe9575d906111f96d2cb4dce6df48f71b4"
        ;;
      Linux:aarch64|Linux:arm64)
        target="aarch64-unknown-linux-musl"
        sha="eb4d9ff6ebd2518152a8308729431a04b3836e71d2bd5ead7aea69f91a71162e"
        ;;
    esac
  fi

  if [[ -n "$target" ]] && command -v curl >/dev/null 2>&1; then
    local url="https://github.com/EmbarkStudios/cargo-about/releases/download/${CARGO_ABOUT_VERSION}/cargo-about-${CARGO_ABOUT_VERSION}-${target}.tar.gz"
    local tmp
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' RETURN
    echo "rust_notices.sh: fetching cargo-about ${CARGO_ABOUT_VERSION} (${target})..." >&2
    curl -fsSL "$url" -o "$tmp/cargo-about.tar.gz"
    sha256_check "$sha" "$tmp/cargo-about.tar.gz"
    tar -xzf "$tmp/cargo-about.tar.gz" -C "$tmp"
    mkdir -p "$TOOL_DIR"
    cp "$tmp/cargo-about-${CARGO_ABOUT_VERSION}-${target}/cargo-about" "$TOOL_DIR/cargo-about"
    chmod +x "$TOOL_DIR/cargo-about"
    echo "$TOOL_DIR/cargo-about"
    return 0
  fi

  echo "rust_notices.sh: no prebuilt cargo-about binary for ${os}/${arch}; installing via cargo..." >&2
  mkdir -p "$TOOL_DIR"
  cargo install --locked --root "$TOOL_DIR" --version "$CARGO_ABOUT_VERSION" cargo-about
  echo "$TOOL_DIR/bin/cargo-about"
}

CARGO_ABOUT_BIN="$(find_or_fetch_cargo_about)"

# Match the features CMake/Corrosion passes to slint-cpp (cmake/GpusolverGui.cmake).
FEATURES="backend-winit,renderer-femtovg,renderer-software,accessibility,std"
TARGET_ARGS=()
if command -v rustc >/dev/null 2>&1; then
  HOST_TRIPLE="$(rustc -vV | awk '/^host:/{print $2}')"
  if [[ -n "$HOST_TRIPLE" ]]; then
    TARGET_ARGS=(--target "$HOST_TRIPLE")
  fi
fi

mkdir -p "$(dirname "$OUT_FILE")"
TMP_OUT="${OUT_FILE}.tmp.$$"
trap 'rm -f "$TMP_OUT"' EXIT

"$CARGO_ABOUT_BIN" generate \
  --offline \
  --config "$SCRIPT_DIR/about.toml" \
  --manifest-path "$MANIFEST" \
  --no-default-features \
  --features "$FEATURES" \
  "${TARGET_ARGS[@]}" \
  -o "$TMP_OUT" \
  "$SCRIPT_DIR/about.hbs"

mv "$TMP_OUT" "$OUT_FILE"
echo "rust_notices.sh: wrote $OUT_FILE ($(wc -l < "$OUT_FILE" | tr -d ' ') lines)"
