#include "browser_nav.hpp"

#include <algorithm>
#include <chrono>

#include "app.hpp"
#include "document.hpp"
#include "runouts_controller.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace {
slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }
}  // namespace

NavController::NavController(Document& doc) : doc_(doc) {
  auto& g = doc_.window()->global<BrowserNav>();
  g.set_pick_cards(pick_feed_.cards);
  g.set_pick_descriptions(pick_feed_.descriptions);
  g.set_pick_suit_colors(pick_feed_.suit_colors);
  g.on_back([this] { doc_.command("nav.back"); });
  g.on_forward([this] { doc_.command("nav.forward"); });
  g.on_pick([this](int card) {
    gs::app::Workspace* ws = doc_.workspace();
    if (!ws) return;
    doc_.emit("nav-pick:" + gs::app::card_name(card));
    typing_.reset();
    if (!ws->browser().pick_card(card))
      doc_.set_status(gs::app::card_face(card) + " cannot be dealt at this chance node (dead)");
  });
  g.on_typed([this](slint::SharedString t) { typed(std::string(t)); });
  g.on_flop_action([this](slint::SharedString id) {  // UA1: Random flop / Last flop in the flop picker
    doc_.command(std::string(id));
  });
  g.on_close_pick([this] {
    if (gs::app::Workspace* ws = doc_.workspace()) ws->browser().close_chance_pick();
    typing_.reset();
    doc_.window()->invoke_focus_browser();
  });
}

// The window is released from the event loop's queue after the Document (~Document), so a callback could still
// arrive in between: point them at nothing (S2 integration review).
NavController::~NavController() {
  busy_timer_.stop();
  auto& g = doc_.window()->global<BrowserNav>();
  g.on_back([] {});
  g.on_forward([] {});
  g.on_pick([](int) {});
  g.on_typed([](slint::SharedString) {});
  g.on_flop_action([](slint::SharedString) {});
  g.on_close_pick([] {});
}

void NavController::open_pick(const std::string& chance_path, int box, int flop_slot) {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws || !ws->browser().source()) return;
  pick_box_ = box;
  typing_.reset();
  doc_.emit("nav-picker-open:" + chance_path);
  ws->browser().open_chance_pick(chance_path, flop_slot);
  doc_.window()->invoke_focus_card_picker();
}

void NavController::chance_clicked(int box) {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return;
  const auto boxes = ws->browser().line_boxes();
  if (box < 0 || size_t(box) >= boxes.size() || boxes[size_t(box)].kind != gs::app::LineBox::Kind::kChance) return;
  open_pick(boxes[size_t(box)].path, box);
}

void NavController::flop_card_clicked(int box, int slot) {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return;
  const auto boxes = ws->browser().line_boxes();
  if (box < 0 || size_t(box) >= boxes.size() || boxes[size_t(box)].kind != gs::app::LineBox::Kind::kChance) return;
  ws->browser().set_flop_slot(slot);  // ⌘ arrows move this card from now on
  open_pick(boxes[size_t(box)].path, box, slot);
}

void NavController::choose_card() {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return;
  const auto target = ws->browser().choose_card_target();
  if (!target) {
    doc_.set_status("Choose Card: no chance node on this line");
    return;
  }
  ws->set_tab(gs::app::Tab::kBrowser);
  int box = -1;
  const auto boxes = ws->browser().line_boxes();
  for (size_t i = 0; i < boxes.size(); ++i)
    if (boxes[i].path == *target && boxes[i].kind == gs::app::LineBox::Kind::kChance) box = int(i);
  open_pick(*target, box);
}

bool NavController::take_digit(int display) {
  if (!doc_.window()->global<BrowserNav>().get_typing_active()) return false;
  typed(std::to_string(display + 1));
  return true;
}

void NavController::typed(const std::string& text) {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return;
  const auto card = typing_.feed(text);
  auto& g = doc_.window()->global<BrowserNav>();
  g.set_typing_pending(ss(typing_.pending()));
  if (!card) return;
  doc_.emit("nav-typed:" + gs::app::card_name(*card));
  if (!ws->browser().deal_typed_card(*card))
    doc_.set_status(gs::app::card_face(*card) + " cannot be dealt here (on the board or dealt before)");
}

bool NavController::escape() {
  gs::app::Workspace* ws = doc_.workspace();
  if (!ws || !ws->browser().chance_pick()) return false;
  ws->browser().close_chance_pick();
  typing_.reset();
  return true;
}

std::string NavController::card_hint() const {
  const gs::app::Workspace* ws = doc_.workspace();
  if (!ws || !ws->browser().source()) return {};
  const auto& b = ws->browser();
  if (b.chance_pick()) return {};
  if (b.at_flop_root()) {  // UA1: only where the flop can be dealt (the strip says why not)
    const auto* s = b.snapshot();
    return s && s->node().flags.postflop_available ? "Flop: type three cards (Qs Jh 2h) or click the box" : "";
  }
  if (b.at_chance_node()) return "Chance node: type a card (8d) or click the box";
  const auto deals = gs::app::deal_steps(b.path());
  if (deals.empty()) return {};
  // The keys as this platform shows them (⌘↑ on macOS, Ctrl+Up elsewhere).
  const auto keys = [](std::string_view a, std::string_view b) {
    const auto text = [](std::string_view id) {
      const auto c = find_shell_command(id);
      return c ? gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) : std::string();
    };
    return text(a) + " " + text(b);
  };
  // UA1: on a flop deal the keys move one of its cards (the last one moved or picked).
  const auto face = [&](const gs::app::DealStep& d) {
    if (!d.flop()) return gs::app::card_face(d.card);
    const int slot = b.flop_slot();
    return "flop card " + gs::app::card_face(d.cards[size_t(slot >= 0 && slot < 3 ? slot : 2)]);
  };
  std::string h = keys("nav.rank_next", "nav.rank_prev") + " rank, " + keys("nav.suit_next", "nav.suit_prev") +
                  " suit: " + face(deals.back());
  if (deals.size() >= 2)
    h += "\n" + keys("nav.outer_rank_next", "nav.outer_rank_prev") + " outer card: " + face(deals[deals.size() - 2]);
  return h;
}

void NavController::apply_pick() {
  const gs::app::Workspace* ws = doc_.workspace();
  auto& g = doc_.window()->global<BrowserNav>();
  const auto* p = ws ? ws->browser().chance_pick() : nullptr;
  if (!p) {
    pick_applied_ = nullptr;
    pick_base_descriptions_.clear();
    pick_suffixes_.clear();
    if (pick_was_open_) {
      pick_was_open_ = false;
      g.set_pick_open(false);
      typing_.reset();
      g.set_typing_pending("");
      if (auto* rc = doc_.runouts()) rc->sync_picker();
      if (doc_.tab() == gs::app::Tab::kBrowser) doc_.window()->invoke_focus_browser();
    }
    return;
  }
  if (!pick_was_open_) doc_.drop_hover();  // the picker opens over the control under the pointer
  pick_was_open_ = true;
  g.set_pick_open(true);
  g.set_pick_box(pick_box_);
  // UA1: a flop picker fills three slots ("Flop: Q♠ J♥ _"), and offers a random and the last flop.
  std::string title = p->title;
  if (p->flop() && !p->loading && p->view.status.ok()) {
    title = "Flop:";
    for (size_t k = 0; k < 3; ++k) title += " " + (k < p->slots.size() ? gs::app::card_face(p->slots[k]) : "_");
  }
  g.set_pick_title(ss(title));
  g.set_pick_loading(p->loading);
  g.set_pick_flop(p->flop());
  g.set_pick_hint(p->flop() ? "Pick three cards (or type Qs Jh 2h); a picked card again removes it · Escape closes"
                            : "Type a card (8d) · Escape closes");
  if (const gs::app::Workspace* w = doc_.workspace()) {
    g.set_pick_can_random_flop(p->flop() && p->view.status.ok() && w->can("nav.random_flop"));
    const auto& last = w->browser().last_flop();
    g.set_pick_can_last_flop(p->flop() && p->view.status.ok() && last.has_value());
    std::string lt = "Last flop:";
    if (last)
      for (const int c : *last) lt += " " + gs::app::card_face(c);
    g.set_pick_last_flop_text(ss(lt));
  }
  if (p == pick_applied_ && p->loading == pick_loading_applied_ && p->slots == pick_slots_applied_) return;
  pick_applied_ = p;
  pick_loading_applied_ = p->loading;
  pick_slots_applied_ = p->slots;
  if (!p->loading && p->view.status.ok()) {
    auto cards = gs::app::picker_cards(p->view, p->flop() ? -1 : p->current);
    for (auto& c : cards)  // the picked flop cards are drawn as chosen
      if (std::find(p->slots.begin(), p->slots.end(), c.card) != p->slots.end())
        c.state = gs::app::PickerState::kCurrent;
    pick_feed_.apply(cards, doc_.app_.settings().appearance.four_colour_deck);
    pick_base_descriptions_.clear();
    pick_base_descriptions_.reserve(cards.size());
    for (const auto& c : cards) pick_base_descriptions_.push_back(c.description);
    if (!pick_suffixes_.empty()) set_pick_description_suffixes(pick_suffixes_);
  } else {
    pick_feed_.apply({}, doc_.app_.settings().appearance.four_colour_deck);
    pick_base_descriptions_.clear();
  }
  if (auto* rc = doc_.runouts()) rc->sync_picker();
}

void NavController::set_pick_description_suffixes(const std::vector<std::string>& suffixes) {
  pick_suffixes_ = suffixes;
  if (pick_base_descriptions_.empty()) return;
  std::vector<slint::SharedString> descs;
  descs.reserve(pick_base_descriptions_.size());
  for (size_t i = 0; i < pick_base_descriptions_.size(); ++i) {
    if (i < suffixes.size() && !suffixes[i].empty())
      descs.push_back(ss(pick_base_descriptions_[i] + suffixes[i]));
    else
      descs.push_back(ss(pick_base_descriptions_[i]));
  }
  pick_feed_.descriptions->set_vector(descs);
}

bool NavController::apply() {
  const gs::app::Workspace* ws = doc_.workspace();
  if (!ws) return false;
  const auto& b = ws->browser();
  auto& g = doc_.window()->global<BrowserNav>();
  g.set_can_back(b.can_back());
  g.set_can_forward(b.can_forward());
  g.set_history_text(b.history().size() > 1
                         ? ss(std::to_string(b.history_pos() + 1) + "/" + std::to_string(b.history().size()))
                         : slint::SharedString());
  g.set_notice(ss(b.notice()));
  if (b.notice() != shown_notice_) {  // gui.md §2.8: "the status bar says so"
    shown_notice_ = b.notice();
    if (!shown_notice_.empty()) doc_.set_status(shown_notice_);
  }
  apply_pick();
  g.set_typing_active(b.source() && (b.at_chance_node() || b.chance_pick()));
  if (!g.get_typing_active() && !typing_.pending().empty()) {
    typing_.reset();
    g.set_typing_pending("");
  }
  g.set_card_hint(ss(card_hint()));
  // Only show the animated busy progress bar (100 Hz animation-tick) while on the Browser tab and waiting
  // on a user-initiated query (navigation, initial load, view-mode query, explicit Refresh) — never for
  // passive live-refresh ticks while solving (S3c).
  const bool on_browser = doc_.tab() == gs::app::Tab::kBrowser;
  const bool track_busy = on_browser && !doc_.passive_live_query();
  const auto busy = track_busy ? b.busy() : gs::app::BrowserModel::Busy{};
  g.set_busy(busy.progress);
  g.set_dim(busy.dim);
  busy_timer_.stop();
  if (track_busy && busy.recheck_ms >= 0) {
    std::weak_ptr<bool> alive = doc_.alive_;
    busy_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(busy.recheck_ms + 5), [this, alive] {
      if (alive.expired()) return;
      doc_.apply_browser();
    });
  } else if (busy.progress) {
    if (!was_busy_) doc_.emit("nav-busy");
  }
  was_busy_ = busy.progress;
  return busy.dim;
}

}  // namespace isolver
