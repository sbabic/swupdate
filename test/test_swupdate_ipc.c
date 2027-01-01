// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026-2027 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

int swupdate_ipc_main(int argc, char *argv[]);
#define main swupdate_ipc_main
#include "../tools/swupdate-ipc.c"
#undef main

static unsigned int ipc_calls;
static int ipc_result;
static const char *last_type, *last_min, *last_max, *last_current;

int __wrap_swupdate_set_version_range_type(const char *type, const char *min,
					   const char *max, const char *current);
int __wrap_swupdate_set_version_range_type(const char *type, const char *min,
					   const char *max, const char *current)
{
	ipc_calls++;
	last_type = type;
	last_min = min;
	last_max = max;
	last_current = current;
	return ipc_result;
}

static int setup(void **state)
{
	(void)state;
	ipc_calls = 0;
	ipc_result = 0;
	last_type = last_min = last_max = last_current = NULL;
	return 0;
}

static int run_setversion(int argc)
{
	static char args[][16] = {
		"swupdate-ipc", "setversion", "1.2.3", "9.8.7", "4.5.6", "recovery", "extra",
	};
	char *argv[8] = { NULL };

	assert_true(argc >= 2 && argc <= 7);
	for (int i = 0; i < argc; i++)
		argv[i] = args[i];
	return swupdate_ipc_main(argc, argv);
}

static void check_versions(void)
{
	assert_int_equal(ipc_calls, 1);
	assert_non_null(last_min);
	assert_non_null(last_max);
	assert_non_null(last_current);
	assert_string_equal(last_min, "1.2.3");
	assert_string_equal(last_max, "9.8.7");
	assert_string_equal(last_current, "4.5.6");
}

static void test_setversion_default_type(void **state)
{
	(void)state;
	assert_int_equal(run_setversion(5), 0);
	check_versions();
	assert_null(last_type);
}

static void test_setversion_update_type(void **state)
{
	(void)state;
	assert_int_equal(run_setversion(6), 0);
	check_versions();
	assert_non_null(last_type);
	assert_string_equal(last_type, "recovery");
}

static void test_setversion_too_few_arguments(void **state)
{
	(void)state;
	for (int argc = 2; argc < 5; argc++)
		assert_int_equal(run_setversion(argc), 1);
	assert_int_equal(ipc_calls, 0);
}

static void test_setversion_too_many_arguments(void **state)
{
	(void)state;
	assert_int_equal(run_setversion(7), 1);
	assert_int_equal(ipc_calls, 0);
}

static void test_setversion_ipc_failure(void **state)
{
	(void)state;
	ipc_result = -EINVAL;
	assert_int_equal(run_setversion(5), 1);
	assert_int_equal(ipc_calls, 1);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup(test_setversion_default_type, setup),
		cmocka_unit_test_setup(test_setversion_update_type, setup),
		cmocka_unit_test_setup(test_setversion_too_few_arguments, setup),
		cmocka_unit_test_setup(test_setversion_too_many_arguments, setup),
		cmocka_unit_test_setup(test_setversion_ipc_failure, setup),
	};

	return cmocka_run_group_tests_name("swupdate_ipc", tests, NULL, NULL);
}
