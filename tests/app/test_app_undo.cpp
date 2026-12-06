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
