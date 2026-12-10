#include "macros.h"
#include "protocol/workspace.h"
#include "test.h"

static void test_special_name(void) {
	char out[SMALEN];

	CHECK(desktop_special_name("notes", out, sizeof(out)));
	CHECK_STREQ(out, "special:notes");

	CHECK(desktop_special_name("special", out, sizeof(out)));
	CHECK_STREQ(out, "special:special");

	CHECK(desktop_special_name("special:music", out, sizeof(out)));
	CHECK_STREQ(out, "special:music");

	// only the exact word and the prefix count, not a longer name
	CHECK(desktop_special_name("specialbar", out, sizeof(out)));
	CHECK_STREQ(out, "special:specialbar");

	CHECK(!desktop_special_name(NULL, out, sizeof(out)));
	CHECK_STREQ(out, "");
	CHECK(!desktop_special_name("", out, sizeof(out)));
	CHECK_STREQ(out, "");

	CHECK(!desktop_special_name("notes", out, 0));
	CHECK(!desktop_special_name("notes", NULL, sizeof(out)));
}

static void run_tests(void) {
	test_special_name();
}

TEST_MAIN(run_tests)
