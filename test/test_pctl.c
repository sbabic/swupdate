// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026-2027 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/select.h>

#include "pctl.h"
#include "swupdate.h"
#include "util.h"

#define WORKER_TIMEOUT_MS 5000

static __thread bool check_command_child, command_exec_failure, fail_command_alloc;
static __thread pid_t command_parent;

int __real_setenv(const char *name, const char *value, int replace);
int __wrap_setenv(const char *name, const char *value, int replace);
char *__real_strerror(int error);
char *__wrap_strerror(int error);
int __real_execve(const char *path, char *const argv[], char *const envp[]);
int __wrap_execve(const char *path, char *const argv[], char *const envp[]);
/* The old command helper has this fixed /bin/sh execl signature. */
int __real_execl(const char *path, const char *arg, ...);
int __wrap_execl(const char *path, const char *arg, ...);
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size);

static long long milliseconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static pid_t fork_worker(void)
{
	pid_t worker = fork();

	assert_true(worker >= 0);
	if (!worker && setpgid(0, 0) < 0)
		_exit(43);
	return worker;
}

/* A stuck command must fail its test and release the worker's descendants. */
static int wait_worker(pid_t worker)
{
	long long deadline = milliseconds() + WORKER_TIMEOUT_MS;
	int status;
	pid_t result;

	for (;;) {
		result = waitpid(worker, &status, WNOHANG);
		if (result == worker)
			break;
		if ((result < 0 && errno != EINTR) || milliseconds() >= deadline) {
			kill(-worker, SIGKILL);
			kill(worker, SIGKILL);
			while (waitpid(worker, &status, 0) < 0 && errno == EINTR)
				;
			fail_msg("pctl worker did not finish normally");
		}
		usleep(1000);
	}
	if (!WIFEXITED(status))
		kill(-worker, SIGKILL);
	assert_true(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* Model credentials only in an isolated worker; never change real test IDs. */
static bool identity_test;
static uid_t test_uid, test_euid, target_uid;
static gid_t test_gid, test_egid, target_gid;
static unsigned int groups_calls;
static int fail_identity_call;
static bool expect_groups_drop, ignore_identity_change;

uid_t __real_getuid(void);
uid_t __wrap_getuid(void);
uid_t __wrap_getuid(void)
{
	return identity_test ? test_uid : __real_getuid();
}

uid_t __real_geteuid(void);
uid_t __wrap_geteuid(void);
uid_t __wrap_geteuid(void)
{
	return identity_test ? test_euid : __real_geteuid();
}

gid_t __real_getgid(void);
gid_t __wrap_getgid(void);
gid_t __wrap_getgid(void)
{
	return identity_test ? test_gid : __real_getgid();
}

gid_t __real_getegid(void);
gid_t __wrap_getegid(void);
gid_t __wrap_getegid(void)
{
	return identity_test ? test_egid : __real_getegid();
}

int __real_setgroups(size_t count, const gid_t *groups);
int __wrap_setgroups(size_t count, const gid_t *groups);
int __wrap_setgroups(size_t count, const gid_t *groups)
{
	if (!identity_test)
		return __real_setgroups(count, groups);
	groups_calls++;
	if (fail_identity_call == 1 || count != 1 || groups[0] != target_gid) {
		errno = EPERM;
		return -1;
	}
	return 0;
}

int __real_setgid(gid_t gid);
int __wrap_setgid(gid_t gid);
int __wrap_setgid(gid_t gid)
{
	if (!identity_test)
		return __real_setgid(gid);
	if (fail_identity_call == 2) {
		errno = EPERM;
		return -1;
	}
	if (!ignore_identity_change) {
		test_gid = gid;
		test_egid = gid;
	}
	return 0;
}

int __real_setuid(uid_t uid);
int __wrap_setuid(uid_t uid);
int __wrap_setuid(uid_t uid)
{
	if (!identity_test)
		return __real_setuid(uid);
	if (fail_identity_call == 3) {
		errno = EPERM;
		return -1;
	}
	if (!ignore_identity_change) {
		test_uid = uid;
		test_euid = uid;
	}
	return 0;
}

void __real_notify_init(void);
void __wrap_notify_init(void);
void __wrap_notify_init(void)
{
	if (!identity_test)
		__real_notify_init();
}

static int identity_callback(const char *cfgname, int argc, char **argv)
{
	(void)cfgname;
	(void)argc;
	(void)argv;
	/* Distinguish callback execution under incorrect IDs from rejection. */
	if (test_uid != target_uid || test_euid != target_uid ||
	    test_gid != target_gid || test_egid != target_gid ||
	    groups_calls != (unsigned int)expect_groups_drop)
		_exit(42);
	return 0;
}

static void check_spawn_identity(uid_t uid, uid_t euid, gid_t gid, gid_t egid,
				 uid_t requested_uid, gid_t requested_gid, int expected)
{
	pid_t worker = fork_worker();

	if (!worker) {
		int status;

		/* Keep the supervisor process table and fake credentials private. */
		identity_test = true;
		test_uid = uid; test_euid = euid;
		test_gid = gid; test_egid = egid;
		target_uid = requested_uid; target_gid = requested_gid;
		groups_calls = 0;
		expect_groups_drop = euid == 0 && requested_uid != 0;
		start_subprocess(SOURCE_UNKNOWN, "identity-test", requested_uid, requested_gid,
				 NULL, NULL, 0, NULL, identity_callback);
		if (waitpid(-1, &status, 0) <= 0 || !WIFEXITED(status))
			_exit(43);
		_exit(WEXITSTATUS(status));
	}
	assert_int_equal(wait_worker(worker), expected);
}

static void test_spawn_matching_identity(void **state)
{
	(void)state;
	check_spawn_identity(1001, 1001, 1002, 1002, 1001, 1002, EXIT_SUCCESS);
	check_spawn_identity(0, 0, 0, 0, 0, 0, EXIT_SUCCESS);
}

static void test_spawn_rejects_unapplied_identity(void **state)
{
	(void)state;
	check_spawn_identity(1001, 1001, 1002, 1002, 2001, 1002, EXIT_FAILURE);
	check_spawn_identity(1001, 1001, 1002, 1002, 1001, 2002, EXIT_FAILURE);
	check_spawn_identity(1001, 1001, 1002, 1002, 0, 0, EXIT_FAILURE);
}

static void test_spawn_rejects_effective_identity_mismatch(void **state)
{
	(void)state;
	check_spawn_identity(1001, 2001, 1002, 1002, 1001, 1002, EXIT_FAILURE);
	check_spawn_identity(1001, 1001, 1002, 2002, 1001, 1002, EXIT_FAILURE);
}

static void test_spawn_privileged_identity_drop(void **state)
{
	(void)state;
	check_spawn_identity(0, 0, 0, 0, 2001, 2002, EXIT_SUCCESS);
	check_spawn_identity(1001, 0, 1002, 0, 2001, 2002, EXIT_SUCCESS);
}

static void test_spawn_identity_syscall_failures(void **state)
{
	(void)state;
	for (fail_identity_call = 1; fail_identity_call <= 3; fail_identity_call++)
		check_spawn_identity(0, 0, 0, 0, 2001, 2002, EXIT_FAILURE);
	fail_identity_call = 0;
}

static void test_spawn_verifies_resulting_identity(void **state)
{
	(void)state;
	ignore_identity_change = true;
	check_spawn_identity(0, 0, 0, 0, 2001, 2002, EXIT_FAILURE);
	ignore_identity_change = false;
}

static bool inspect_pipes, missing_cloexec;
static __thread bool high_command_fd, raised_command_fd;

static int inspect_pipe(int ret, int fds[2])
{
	if (!ret && inspect_pipes &&
	    (!(fcntl(fds[0], F_GETFD) & FD_CLOEXEC) ||
	     !(fcntl(fds[1], F_GETFD) & FD_CLOEXEC)))
		missing_cloexec = true;
	if (!ret && high_command_fd) {
		int high = fcntl(fds[0], F_DUPFD_CLOEXEC, FD_SETSIZE);

		if (high < 0) {
			close(fds[0]);
			close(fds[1]);
			return -1;
		}
		close(fds[0]);
		fds[0] = high;
		raised_command_fd = true;
	}
	return ret;
}

static int fail_pipe_at = -1;
static unsigned int pipe_calls;
static int canary_pipe[2];

int __real_pipe(int fds[2]);
int __real_pipe2(int fds[2], int flags);
int __wrap_pipe(int fds[2]);
int __wrap_pipe2(int fds[2], int flags);

static bool fail_pipe(int fds[2])
{
	if (fail_pipe_at < 0 || pipe_calls++ != (unsigned int)fail_pipe_at)
		return false;
	/* Seed the unused slot so an accidental cleanup close is observable. */
	fds[0] = canary_pipe[0];
	fds[1] = canary_pipe[1];
	errno = EMFILE;
	return true;
}

int __wrap_pipe(int fds[2])
{
	if (fail_pipe(fds))
		return -1;
	return inspect_pipe(__real_pipe(fds), fds);
}

int __wrap_pipe2(int fds[2], int flags)
{
	if (fail_pipe(fds))
		return -1;
	return inspect_pipe(__real_pipe2(fds, flags), fds);
}

static void test_command_pipe_creation_failure(void **state)
{
	(void)state;
	for (int failed = 0; failed < 3; failed += 2) {
		pid_t worker = fork_worker();

		if (!worker) {
			int ret, preserved;

			if (pipe(canary_pipe) < 0)
				_exit(43);
			pipe_calls = 0;
			fail_pipe_at = failed;
			ret = run_system_cmd("exit 0");
			fail_pipe_at = -1;
			preserved = fcntl(canary_pipe[0], F_GETFD) >= 0 &&
				fcntl(canary_pipe[1], F_GETFD) >= 0;
			close(canary_pipe[0]);
			close(canary_pipe[1]);
			_exit(ret == -EFAULT && preserved ? 0 : 42);
		}
		assert_int_equal(wait_worker(worker), 0);
	}
}

static void test_command_pipe_cloexec(void **state)
{
	pid_t worker = fork_worker();

	(void)state;
	if (!worker) {
		int ret;

		inspect_pipes = true;
		ret = run_system_cmd("exit 0");
		_exit(!ret && !missing_cloexec ? 0 : 42);
	}
	assert_int_equal(wait_worker(worker), 0);
}

static void check_command_fds(bool input_required, bool close_stdin)
{
	pid_t worker = fork_worker();

	if (!worker) {
		const char *metadata =
			"printf info >&$SWUPDATE_INFO_FD && printf warn >&$SWUPDATE_WARN_FD";
		const char *input_command =
			"read value && test \"$value\" = fixture && printf info >&$SWUPDATE_INFO_FD && "
			"printf warn >&$SWUPDATE_WARN_FD";
		int input[2], ret;

		for (int fd = 3; fd < 64; fd++)
			close(fd);
		if (close_stdin)
			close(STDIN_FILENO);
		if (input_required) {
			if (pipe2(input, O_CLOEXEC) || write(input[1], "fixture\n", 8) != 8)
				_exit(43);
			ret = run_system_cmd_with_fdin(input_command, input);
			close(input[0]);
			close(input[1]);
		} else {
			ret = run_system_cmd(metadata);
		}
		_exit(ret);
	}
	assert_int_equal(wait_worker(worker), 0);
}

static void test_command_metadata_fds(void **state)
{
	(void)state;
	check_command_fds(false, false);
}

static void test_command_input_and_metadata_fds(void **state)
{
	(void)state;
	check_command_fds(true, false);
}

static void test_command_closed_stdin(void **state)
{
	(void)state;
	check_command_fds(true, true);
}

static void test_command_rejects_unmonitorable_fd(void **state)
{
	int result;

	(void)state;
	raised_command_fd = false;
	high_command_fd = true;
	result = run_system_cmd("exit 0");
	high_command_fd = false;
	if (!raised_command_fd)
		skip();
	assert_int_equal(result, -EFAULT);
}

static bool in_command_child(void)
{
	return check_command_child && getpid() != command_parent;
}

static void command_term_handler(int signum)
{
	(void)signum;
	_exit(46);
}

int __wrap_setenv(const char *name, const char *value, int replace)
{
	if (in_command_child() && !command_exec_failure)
		_exit(42); /* Report the unsafe operation instead of exercising a lock. */
	return __real_setenv(name, value, replace);
}

char *__wrap_strerror(int error)
{
	if (in_command_child())
		_exit(43);
	return __real_strerror(error);
}

int __wrap_execve(const char *path, char *const argv[], char *const envp[])
{
	if (in_command_child()) {
		struct sigaction action;
		sigset_t mask;

		if (sigaction(SIGPIPE, NULL, &action) || sigprocmask(SIG_SETMASK, NULL, &mask) ||
		    action.sa_handler != SIG_DFL || sigismember(&mask, SIGPIPE) ||
		    !sigismember(&mask, SIGUSR2))
			_exit(44);
		if (sigaction(SIGTERM, NULL, &action) || action.sa_handler != SIG_DFL)
			_exit(47);
		if (sigaction(SIGUSR1, NULL, &action) || action.sa_handler != SIG_IGN)
			_exit(48);
	}
	if (in_command_child() && command_exec_failure) {
		errno = ENOENT;
		return -1;
	}
	return __real_execve(path, argv, envp);
}

int __wrap_execl(const char *path, const char *arg, ...)
{
	va_list args;
	const char *option, *command;

	if (in_command_child() && command_exec_failure) {
		errno = ENOENT;
		return -1;
	}
	va_start(args, arg);
	option = va_arg(args, const char *);
	command = va_arg(args, const char *);
	va_end(args);
	return __real_execl(path, arg, option, command, (char *)NULL);
}

void *__wrap_calloc(size_t count, size_t size)
{
	if (fail_command_alloc) {
		fail_command_alloc = false;
		return NULL;
	}
	return __real_calloc(count, size);
}

static void test_command_preserves_parent_environment(void **state)
{
	pid_t worker = fork_worker();
	(void)state;
	if (!worker) {
		setenv("SWUPDATE_INFO_FD", "parent-info", 1);
		setenv("SWUPDATE_WARN_FD", "parent-warn", 1);
		setenv("SWUPDATE_COMMAND_FIXTURE", "fixture", 1);
		int result = run_system_cmd("test \"$SWUPDATE_INFO_FD\" = 3 && "
			"test \"$SWUPDATE_WARN_FD\" = 4 && test \"$SWUPDATE_COMMAND_FIXTURE\" = fixture");
		if (result || strcmp(getenv("SWUPDATE_INFO_FD"), "parent-info") ||
		    strcmp(getenv("SWUPDATE_WARN_FD"), "parent-warn"))
			_exit(42);
		/* An empty process environment must also work. */
		extern char **environ;

		environ = NULL;
		_exit(run_system_cmd("test \"$SWUPDATE_INFO_FD\" = 3 && "
			"test \"$SWUPDATE_WARN_FD\" = 4"));
	}
	assert_int_equal(wait_worker(worker), 0);
}

static void check_command_pre_exec(bool fail_exec)
{
	pid_t worker = fork_worker();

	if (!worker) {
		notify_init();
		wait_threads_ready();
		loglevel = ERRORLEVEL;
		sigset_t blocked;

		sigemptyset(&blocked);
		sigaddset(&blocked, SIGPIPE);
		sigaddset(&blocked, SIGUSR2);
		signal(SIGPIPE, SIG_IGN);
		signal(SIGTERM, command_term_handler);
		signal(SIGUSR1, SIG_IGN);
		sigprocmask(SIG_BLOCK, &blocked, NULL);
		command_parent = getpid();
		check_command_child = true;
		command_exec_failure = fail_exec;
		int result = run_system_cmd("exit 0");
		struct sigaction action;
		sigset_t mask;

		if (sigaction(SIGPIPE, NULL, &action) || sigprocmask(SIG_SETMASK, NULL, &mask) ||
		    action.sa_handler != SIG_IGN || !sigismember(&mask, SIGPIPE) ||
		    !sigismember(&mask, SIGUSR2))
			_exit(45);
		if (sigaction(SIGTERM, NULL, &action) || action.sa_handler != command_term_handler)
			_exit(49);
		_exit(result);
	}
	assert_int_equal(wait_worker(worker), fail_exec ? 1 : 0);
}

static void test_command_avoids_child_setenv(void **state)
{
	(void)state;
	check_command_pre_exec(false);
}

static void test_command_exec_failure_avoids_child_logging(void **state)
{
	(void)state;
	check_command_pre_exec(true);
}

static void test_command_environment_allocation_failure(void **state)
{
	(void)state;
	fail_command_alloc = true;
	int result = run_system_cmd("exit 0");

	fail_command_alloc = false;
	assert_int_equal(result, -ENOMEM);
}

static int environment_callback(int argc, char **argv)
{
	return argc == 1 && !strcmp(argv[0], "fixture") &&
		!strcmp(getenv("SWUPDATE_INFO_FD"), "3") &&
		!strcmp(getenv("SWUPDATE_WARN_FD"), "4") ? 7 : 42;
}

static void test_function_callback_environment_and_status(void **state)
{
	char argument[] = "fixture";
	char *args[] = { argument, NULL };
	(void)state;
	assert_int_equal(run_function_background(environment_callback, 1, args), 7);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_command_preserves_parent_environment),
		cmocka_unit_test(test_command_avoids_child_setenv),
		cmocka_unit_test(test_command_exec_failure_avoids_child_logging),
		cmocka_unit_test(test_command_environment_allocation_failure),
		cmocka_unit_test(test_function_callback_environment_and_status),
		cmocka_unit_test(test_spawn_matching_identity),
		cmocka_unit_test(test_spawn_rejects_unapplied_identity),
		cmocka_unit_test(test_spawn_rejects_effective_identity_mismatch),
		cmocka_unit_test(test_spawn_privileged_identity_drop),
		cmocka_unit_test(test_spawn_identity_syscall_failures),
		cmocka_unit_test(test_spawn_verifies_resulting_identity),
		cmocka_unit_test(test_command_pipe_creation_failure),
		cmocka_unit_test(test_command_pipe_cloexec),
		cmocka_unit_test(test_command_metadata_fds),
		cmocka_unit_test(test_command_input_and_metadata_fds),
		cmocka_unit_test(test_command_closed_stdin),
		cmocka_unit_test(test_command_rejects_unmonitorable_fd),
	};

	return cmocka_run_group_tests_name("pctl", tests, NULL, NULL);
}
