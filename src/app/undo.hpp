// C3' app core: an undo stack for setup edits, range painting and tree edits (gui.md §2.12 "Undo"; the
// range editor sheet keeps its own stack, D29). Browser navigation is not undoable: it has Back / Forward.
// Header-only; UI thread only.
//
// S1 additions: a clean state (the document's "Edited" marker: is_clean() after undoing back to the saved
// state, never clean again once that state is unreachable), and groups (begin_group() / end_group()) so one
// drag of range painting is one undo step.
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gs::app {

class UndoStack {
 public:
  struct Entry {
    std::string label;  // "Edit Range", shown as "Undo Edit Range"
    std::function<void()> undo, redo;
  };

  explicit UndoStack(size_t limit = 200) : limit_(limit) {}

  // Records an edit that has already been applied; clears the redo side. Inside a group the edit joins the
  // group's entry instead.
  void push(std::string label, std::function<void()> undo, std::function<void()> redo) {
    if (group_depth_ > 0) {
      if (group_.label.empty()) group_.label = std::move(label);
      group_undo_.push_back(std::move(undo));
      group_redo_.push_back(std::move(redo));
      return;
    }
    commit({std::move(label), std::move(undo), std::move(redo)});
  }
  // Groups nest; the outermost end_group() records one entry (none if nothing was pushed). `label`
  // overrides the first pushed label when not empty.
  void begin_group(std::string label = {}) {
    if (group_depth_++ == 0) {
      group_ = {std::move(label), {}, {}};
      group_undo_.clear();
      group_redo_.clear();
    }
  }
  void end_group() {
    if (group_depth_ == 0 || --group_depth_ > 0 || group_undo_.empty()) return;
    auto undos = std::move(group_undo_);
    auto redos = std::move(group_redo_);
    group_undo_.clear();
    group_redo_.clear();
    commit({std::move(group_.label),
            [u = std::move(undos)] {
              for (auto it = u.rbegin(); it != u.rend(); ++it) (*it)();
            },
            [r = std::move(redos)] {
              for (const auto& f : r) f();
            }});
  }
  bool in_group() const { return group_depth_ > 0; }

  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }
  std::string undo_title() const { return can_undo() ? "Undo " + undo_.back().label : "Undo"; }
  std::string redo_title() const { return can_redo() ? "Redo " + redo_.back().label : "Redo"; }
  bool undo() {
    if (!can_undo()) return false;
    Entry e = std::move(undo_.back());
    undo_.pop_back();
    e.undo();
    redo_.push_back(std::move(e));
    ++revision_;
    return true;
  }
  bool redo() {
    if (!can_redo()) return false;
    Entry e = std::move(redo_.back());
    redo_.pop_back();
    e.redo();
    undo_.push_back(std::move(e));
    ++revision_;
    return true;
  }
  void clear() {
    clean_ = is_clean() ? std::optional<size_t>(0) : std::nullopt;
    undo_.clear();
    redo_.clear();
    ++revision_;
  }
  // Forgets the redo side (S2 U3: a coalesced typing burst that ended where it began leaves no step).
  void drop_redo() {
    if (redo_.empty()) return;
    if (clean_ && *clean_ > undo_.size()) clean_.reset();  // the saved state was on the redo side
    redo_.clear();
    ++revision_;
  }
  // Changes on every push / undo / redo / clear / drop_redo: the "Edited" title marker compares it with the revision at
  // the last save.
  size_t revision() const { return revision_; }

  // The current state is the saved one (call mark_clean() after a save).
  void mark_clean() { clean_ = undo_.size(); }
  bool is_clean() const { return clean_ && *clean_ == undo_.size(); }
  size_t size() const { return undo_.size(); }

 private:
  void commit(Entry e) {
    if (clean_ && *clean_ > undo_.size()) clean_.reset();  // the saved state was on the redo side
    redo_.clear();
    undo_.push_back(std::move(e));
    if (undo_.size() > limit_) {
      undo_.erase(undo_.begin());
      if (clean_) {
        if (*clean_ == 0)
          clean_.reset();
        else
          --*clean_;
      }
    }
    ++revision_;
  }

  size_t limit_;
  std::vector<Entry> undo_, redo_;
  size_t revision_ = 0;
  std::optional<size_t> clean_ = 0;  // undo depth of the saved state; nullopt = unreachable
  int group_depth_ = 0;
  Entry group_;
  std::vector<std::function<void()>> group_undo_, group_redo_;
};

}  // namespace gs::app
