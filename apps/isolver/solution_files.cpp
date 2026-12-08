#include "solution_files.hpp"

#include "app.hpp"
#include "app/library.hpp"
#include "app/solution_sheet.hpp"
#include "document.hpp"

namespace isolver {

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::shared_ptr<slint::VectorModel<InfoRow>> rows_model(const std::vector<gs::app::SheetRow>& rows) {
  auto m = std::make_shared<slint::VectorModel<InfoRow>>();
  for (const auto& r : rows) m->push_back(InfoRow{ss(r.label), ss(r.value)});
  return m;
}

}  // namespace

SolutionFilesController::SolutionFilesController(Document& doc) : doc_(doc) {
  auto& g = doc_.window()->global<BrowserNav>();
  g.on_save_mode_selected([this](int index) { select_mode(index); });
  g.on_save_accepted([this] { accept(); });
  g.on_save_cancelled([this] { cancel(); });
  g.on_edit_as_new([this] { doc_.command("file.edit_as_new"); });
  g.on_continue_solving([this] { doc_.continue_solving(); });
  g.on_panel_clicked([this] { doc_.app_.note_activated(doc_); });
  apply_browse();
}

SolutionFilesController::~SolutionFilesController() {
  auto& g = doc_.window()->global<BrowserNav>();
  g.on_save_mode_selected([](int) {});
  g.on_save_accepted([] {});
  g.on_save_cancelled([] {});
  g.on_edit_as_new([] {});
  g.on_continue_solving([] {});
  g.on_panel_clicked([] {});
}

bool SolutionFilesController::sheet_open() const { return doc_.window()->global<BrowserNav>().get_save_open(); }

bool SolutionFilesController::show_save_sheet() {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return false;
  const auto folder =
      gs::app::proposed_solution_path(doc_.app_.settings().library_root_path(), "x").parent_path();
  const gs::app::SaveSolutionSheet s = gs::app::save_solution_sheet(*ws, folder);
  if (!s.can_save) return false;
  auto& g = doc_.window()->global<BrowserNav>();
  g.set_save_title(ss(s.title));
  g.set_save_message(ss(s.message));
  g.set_save_rows(rows_model(s.rows));
  std::vector<gs::app::SheetRow> modes;
  auto avail = std::make_shared<slint::VectorModel<bool>>();
  save_modes_.clear();
  save_available_.clear();
  int selected = 0;
  for (size_t i = 0; i < s.modes.size(); ++i) {
    modes.push_back({s.modes[i].name, s.modes[i].detail});
    avail->push_back(s.modes[i].available);
    save_modes_.push_back(s.modes[i].mode);
    save_available_.push_back(s.modes[i].available);
    if (s.modes[i].selected) selected = int(i);
  }
  g.set_save_modes(rows_model(modes));
  g.set_save_mode_available(avail);
  g.set_save_mode(selected);
  g.set_save_note(ss(s.note));
  g.set_save_can(s.can_save);
  g.set_save_open(true);
  doc_.drop_hover();  // no tooltip of the control under the pointer over the sheet
  doc_.window()->invoke_focus_save_sheet();
  doc_.emit("save-sheet:open");
  return true;
}

void SolutionFilesController::select_mode(int index) {
  if (index < 0 || size_t(index) >= save_available_.size() || !save_available_[size_t(index)]) return;
  doc_.window()->global<BrowserNav>().set_save_mode(index);
  doc_.emit("save-sheet:mode:" + std::to_string(index));
}

void SolutionFilesController::accept() {
  auto& g = doc_.window()->global<BrowserNav>();
  if (!g.get_save_open()) return;
  const int idx = g.get_save_mode();
  const gs::api::SaveMode mode =
      idx >= 0 && size_t(idx) < save_modes_.size() ? save_modes_[size_t(idx)] : gs::api::SaveMode::kStandard;
  g.set_save_open(false);
  doc_.emit("save-sheet:save");
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return;
  doc_.handle(ws->perform_save_solution(mode));  // kNeedsPath: the save dialog (Document::ask_path)
  doc_.refresh_menus();
}

void SolutionFilesController::cancel() {
  auto& g = doc_.window()->global<BrowserNav>();
  if (!g.get_save_open()) return;
  g.set_save_open(false);
  doc_.emit("save-sheet:cancel");
  doc_.window()->invoke_focus_browser();
}

void SolutionFilesController::apply_browse() {
  gs::app::Workspace* ws = doc_.workspace();
  auto& g = doc_.window()->global<BrowserNav>();
  const bool browse = ws && ws->browse_mode();
  g.set_browse(browse);
  g.set_browse_resumable(ws && ws->can_continue_solution());
  if (!browse) return;
  if (ws->parked()) {
    g.set_open_title(ss(ws->solution_file().filename().string()));
    g.set_open_phase(ss("Parked to save memory — focus this window to reload"));
    g.set_open_rows(rows_model({}));
    g.set_open_memory(ss(""));
    g.set_open_fits(true);
    g.set_open_busy(false);
    g.set_open_failed(false);
    g.set_open_error(ss(""));
    g.set_browse_banner(ss(ws->solution_file().filename().string() + "  ·  parked"));
    return;
  }
  const gs::app::OpenSolutionInfo o = gs::app::open_solution_info(ws->loader());
  g.set_open_title(ss(o.title));
  g.set_open_phase(ss(o.phase));
  g.set_open_rows(rows_model(o.rows));
  g.set_open_memory(ss(o.memory));
  g.set_open_fits(o.fits);
  g.set_open_busy(o.busy);
  g.set_open_failed(o.failed);
  g.set_open_error(ss(o.error));
  g.set_browse_banner(ss(gs::app::browse_banner(ws->loader())));
  // The Workspace switches to the Browser once the .isol is open; show it (Document::tick does not).
  if (ws->loader().phase() == gs::app::SolutionLoader::Phase::kOpen) doc_.apply_view();
}

}  // namespace isolver
