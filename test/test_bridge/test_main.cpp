#include <bridge.h>
#include <string>
#include <unity.h>

void setUp() {}
void tearDown() {}

// Feeds `input` and returns what happened: H for HELLO, the byte itself for BYTE, and "[no status]" for END.
static std::string run(bridge::Parser &p, const std::string &input) {
  std::string out;
  for (char c : input) {
    switch (p.feed(c)) {
    case bridge::Parser::HELLO: out += 'H'; break;
    case bridge::Parser::BYTE: out += c; break;
    case bridge::Parser::END: out += "[" + std::to_string(p.no) + " " + std::to_string(p.status) + "]"; break;
    default: break;
    }
  }
  return out;
}

static void test_reply_with_body() {
  bridge::Parser p;
  TEST_ASSERT_EQUAL_STRING("Hab\ncd[3 200]", run(p, "HI\nDATA 3 5\nab\ncdEND 3 200\n").c_str());
  TEST_ASSERT_EQUAL(3, p.no);
}

static void test_body_bytes_are_not_read_as_commands() {
  bridge::Parser p;
  TEST_ASSERT_EQUAL_STRING("HI\n", run(p, "DATA 1 3\nHI\n").c_str());
}

static void test_garbage_and_errors() {
  bridge::Parser p;
  TEST_ASSERT_EQUAL_STRING("[7 -1]", run(p, "\x01\x02junk\nDATA 1 99999\nEND 7 -1\n").c_str());
  std::string longLine(100, 'x');
  TEST_ASSERT_EQUAL_STRING("H", run(p, longLine + "\nHI\n").c_str());
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_reply_with_body);
  RUN_TEST(test_body_bytes_are_not_read_as_commands);
  RUN_TEST(test_garbage_and_errors);
  return UNITY_END();
}
