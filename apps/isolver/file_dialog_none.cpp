// Platforms without a native file dialog in the shell yet (Windows until P5 adds IFileDialog): the app
// uses the in-app path dialog (file_dialog.hpp, make_file_dialogs).
#include "file_dialog.hpp"

namespace isolver {

std::unique_ptr<FileDialogs> make_native_dialogs(std::string_view) { return nullptr; }

}  // namespace isolver
