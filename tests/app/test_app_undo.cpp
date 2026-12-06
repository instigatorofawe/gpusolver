// C3' undo stack.
#include "app/undo.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_undo_stack) {
  int v = 0;
  UndoStack u(2);
  CHECK(!u.can_undo());
  CHECK(u.undo_title() == "Undo");
  auto set = [&](int from, int to, const char* label) {
    v = to;
    u.push(label, [&v, from] { v = from; }, [&v, to] { v = to; });
  };
  set(0, 1, "A");
  set(1, 2, "B");
  set(2, 3, "C");  // limit 2: "A" drops out
  CHECK(u.undo_title() == "Undo C");
  CHECK(u.undo());
  CHECK_EQ(v, 2);
  CHECK(u.undo());
  CHECK_EQ(v, 1);
  CHECK(!u.undo());
  CHECK(u.redo_title() == "Redo B");
  CHECK(u.redo());
  CHECK_EQ(v, 2);
  const size_t r = u.revision();
  set(2, 5, "D");  // a new edit clears the redo side
  CHECK(!u.can_redo());
  CHECK(u.revision() != r);
}

TEST(app_undo_groups_and_clean_state) {
  UndoStack u;
  int a = 0, b = 0;
  auto set = [&u](int& var, int to, const std::string& label) {
    const int from = var;
    var = to;
    u.push(label, [&var, from] { var = from; }, [&var, to] { var = to; });
  };
  CHECK(u.is_clean());  // a new stack is at the opened (saved) state
  u.begin_group("Paste Config");
  CHECK(u.in_group());
  set(a, 1, "A");
  u.begin_group();  // nested groups join the outer one
  set(b, 2, "B");
  u.end_group();
  set(a, 3, "A2");
  u.end_group();
  CHECK(!u.in_group());
  CHECK_EQ(u.size(), size_t(1));
  CHECK(u.undo_title() == "Undo Paste Config");
  CHECK(!u.is_clean());
  CHECK(u.undo());  // reverse order: a 3 -> 1, b 2 -> 0, a 1 -> 0
  CHECK_EQ(a, 0);
  CHECK_EQ(b, 0);
  CHECK(u.is_clean());
  CHECK(u.redo());
  CHECK_EQ(a, 3);
  CHECK_EQ(b, 2);
  u.mark_clean();  // saved here
  CHECK(u.is_clean());
  set(a, 4, "A3");
  CHECK(!u.is_clean());
  CHECK(u.undo());
  CHECK(u.is_clean());
  CHECK(u.undo());  // before the save
  CHECK(!u.is_clean());
  set(b, 9, "B2");  // the saved state was on the redo side: unreachable now
  CHECK(!u.is_clean());
  CHECK(u.undo());
  CHECK(!u.is_clean());
  u.begin_group("Empty");
  u.end_group();  // nothing pushed: no entry
  CHECK(!u.can_undo());
}
