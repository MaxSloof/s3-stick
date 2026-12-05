#include <menu.h>
#include <unity.h>

void setUp() {}
void tearDown() {}

static void test_back_returns_to_the_item_you_came_from() {
  menu::State m;
  m.enter(menu::ROOT);
  m.next(4);
  m.enter(menu::COMPUTERS);
  m.next(3);
  m.next(3);
  m.enter(menu::COMPUTER);
  m.back();
  TEST_ASSERT_EQUAL(menu::COMPUTERS, m.page);
  TEST_ASSERT_EQUAL(2, m.cursor);
  m.back();
  TEST_ASSERT_EQUAL(menu::ROOT, m.page);
  TEST_ASSERT_EQUAL(1, m.cursor);
  m.back();
  TEST_ASSERT_EQUAL(menu::CLOSED, m.page);
}

static void test_cursor_wraps_and_stays_visible() {
  menu::State m;
  m.enter(menu::ROOT);
  for (int i = 0; i < 6; i++) m.next(8);
  TEST_ASSERT_EQUAL(2, m.top(5));
  m.next(8);
  m.next(8);
  TEST_ASSERT_EQUAL(0, m.cursor);
  TEST_ASSERT_EQUAL(0, m.top(5));
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_back_returns_to_the_item_you_came_from);
  RUN_TEST(test_cursor_wraps_and_stays_visible);
  return UNITY_END();
}
