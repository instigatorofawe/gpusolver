// C3' app core: an undo stack for setup edits, range painting and tree edits (gui.md §2.12 "Undo"; the
// range editor sheet keeps its own stack, D29). Browser navigation is not undoable: it has Back / Forward.
// Header-only; UI thread only.
#pragma once

#include <cstddef>
#include <functional>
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

  // Records an edit that has already been applied; clears the redo side.
  void push(std::string label, std::function<void()> undo, std::function<void()> redo) {
    redo_.clear();
    undo_.push_back({std::move(label), std::move(undo), std::move(redo)});
    if (undo_.size() > limit_) undo_.erase(undo_.begin());
    ++revision_;
  }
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
    undo_.clear();
    redo_.clear();
    ++revision_;
  }
  // Changes on every push / undo / redo / clear: the "Edited" title marker compares it with the revision at
  // the last save.
  size_t revision() const { return revision_; }

 private:
  size_t limit_;
  std::vector<Entry> undo_, redo_;
  size_t revision_ = 0;
};

}  // namespace gs::app
