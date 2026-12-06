// C3' app core: small file helpers shared by the persisted models (settings, documents, recent files, UI
// state, favorites, ranges). std::filesystem only, so they build on macOS, Linux and Windows.
#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace gs::app {

// The whole file, or nullopt (with `error`) when it cannot be read.
std::optional<std::string> read_file(const std::filesystem::path& file, std::string* error = nullptr);
// Writes `text` to a temporary file beside `file` and renames it over `file` (atomic replace on one
// volume); creates the parent directories. False with `error` on failure (the old file is untouched).
bool write_file_atomic(const std::filesystem::path& file, const std::string& text, std::string* error = nullptr);

// A file name component from free text: path separators and characters Windows rejects become '-',
// leading / trailing dots and spaces are dropped, empty becomes "untitled".
std::string sanitize_file_name(const std::string& name);
// `dir / (stem + ext)`, or `stem-2 + ext`, `stem-3 + ext`, ... when that exists.
std::filesystem::path unique_path(const std::filesystem::path& dir, const std::string& stem, const std::string& ext);

}  // namespace gs::app
