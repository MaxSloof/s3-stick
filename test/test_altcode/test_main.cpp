#include <altcode.h>
#include <unity.h>

void setUp() {}
void tearDown() {}

static void test_decodes_dutch_text() {
  const char *p = "eë€";
  TEST_ASSERT_EQUAL_UINT32('e', altcode::nextCodepoint(p));
  TEST_ASSERT_EQUAL_UINT32(0xEB, altcode::nextCodepoint(p));
  TEST_ASSERT_EQUAL_UINT32(0x20AC, altcode::nextCodepoint(p));
  TEST_ASSERT_EQUAL_CHAR('\0', *p);
}

static void test_truncated_sequence_does_not_run_past_end() {
  const char s[] = {(char)0xC3, 0};
  const char *p = s;
  TEST_ASSERT_EQUAL_UINT32(0xFFFD, altcode::nextCodepoint(p));
  TEST_ASSERT_EQUAL_CHAR('\0', *p);
}

static void test_cp1252_mapping() {
  TEST_ASSERT_EQUAL_UINT8(233, altcode::cp1252(0xE9));   // é -> Alt+0233
  TEST_ASSERT_EQUAL_UINT8(128, altcode::cp1252(0x20AC)); // € -> Alt+0128
  TEST_ASSERT_EQUAL_UINT8(151, altcode::cp1252(0x2014)); // — -> Alt+0151
  TEST_ASSERT_EQUAL_UINT8(0, altcode::cp1252(0x1F600));  // emoji: no mapping
}

static void test_dead_keys_use_alt_codes() {
  TEST_ASSERT_TRUE(altcode::needsAltCode('\''));
  TEST_ASSERT_TRUE(altcode::needsAltCode('^'));
  TEST_ASSERT_FALSE(altcode::needsAltCode('a'));
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_decodes_dutch_text);
  RUN_TEST(test_truncated_sequence_does_not_run_past_end);
  RUN_TEST(test_cp1252_mapping);
  RUN_TEST(test_dead_keys_use_alt_codes);
  return UNITY_END();
}
