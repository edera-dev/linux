// SPDX-License-Identifier: GPL-2.0
/*
 * Edera's FUSE_EDERA_LOCK_RETRY: a server that sets it answers a conflicting
 * FUSE_SETLKW with EOPNOTSUPP instead of waiting, and the kernel polls with
 * FUSE_SETLK. The waiter must get the lock soon after it is free, stay
 * killable, and leave no lock on the server when its descriptor is closed
 * while it waits.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "fuse_lock_server.h"
#include "../../kselftest_harness.h"

static int lk(int fd, int cmd, short type, off_t start, off_t len)
{
	struct flock fl = {
		.l_type = type,
		.l_whence = SEEK_SET,
		.l_start = start,
		.l_len = len,
	};

	return fcntl(fd, cmd, &fl) ? errno : 0;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Wait up to 5 s until the server has seen a polling FUSE_SETLK. */
static bool saw_poll(struct fls *s)
{
	unsigned long setlk, setlkw, unlock;
	int i;

	for (i = 0; i < 1000; i++) {
		fls_counters(s, &setlk, &setlkw, &unlock);
		if (setlk)
			return true;
		usleep(5000);
	}
	return false;
}

struct waiter {
	int fd;
	int res;
	long done_ms;
};

static void *wait_for_lock(void *arg)
{
	struct waiter *w = arg;

	w->res = lk(w->fd, F_SETLKW, F_WRLCK, 0, 5);
	w->done_ms = now_ms();
	return NULL;
}

FIXTURE(retry) {
	struct fls srv;
	char dir[64];
	char path[80];
};

FIXTURE_SETUP(retry)
{
#ifndef FUSE_EDERA_LOCK_RETRY
	SKIP(return, "FUSE_EDERA_LOCK_RETRY is not in these headers");
#else
	if (geteuid() != 0)
		SKIP(return, "mounting fuse needs root");
	strcpy(self->dir, "/tmp/fuse_retry_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/f", self->dir);
	if (fls_mount(&self->srv, self->dir, FUSE_EDERA_LOCK_RETRY)) {
		rmdir(self->dir);
		SKIP(return, "fuse is not available: %s", strerror(errno));
	}
	ASSERT_TRUE(fls_set(&self->srv, FLS_HOST, 0, 9, F_WRLCK));
#endif
}

FIXTURE_TEARDOWN(retry)
{
	if (!self->srv.running)
		return;
	fls_stop(&self->srv, self->dir);
	rmdir(self->dir);
}

TEST_F(retry, waiter_polls_and_gets_the_lock)
{
	struct waiter w = { .fd = open(self->path, O_RDWR) };
	unsigned long setlk, setlkw, unlock;
	struct timespec ts;
	pthread_t t;
	long released;

	ASSERT_LE(0, w.fd);
	ASSERT_EQ(0, pthread_create(&t, NULL, wait_for_lock, &w));
	ASSERT_TRUE(saw_poll(&self->srv));
	fls_counters(&self->srv, &setlk, &setlkw, &unlock);
	EXPECT_EQ(1, setlkw);
	EXPECT_LE(1, setlk);
	released = now_ms();
	ASSERT_TRUE(fls_set(&self->srv, FLS_HOST, 0, 9, F_UNLCK));
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 5;
	ASSERT_EQ(0, pthread_timedjoin_np(t, NULL, &ts));
	EXPECT_EQ(0, w.res);
	EXPECT_GT(2000, w.done_ms - released);
	EXPECT_EQ(1, fls_count(&self->srv, FLS_HOST));
	close(w.fd);
	EXPECT_EQ(0, fls_count(&self->srv, FLS_HOST));
}

TEST_F(retry, waiter_can_be_killed)
{
	pid_t pid = fork();
	int status, i;

	ASSERT_LE(0, pid);
	if (pid == 0) {
		int fd = open(self->path, O_RDWR);

		lk(fd, F_SETLKW, F_WRLCK, 0, 5);
		_exit(0);
	}
	ASSERT_TRUE(saw_poll(&self->srv));
	kill(pid, SIGKILL);
	for (i = 0; i < 200; i++) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			break;
		usleep(10000);
	}
	ASSERT_GT(200, i);
	EXPECT_TRUE(WIFSIGNALED(status));
	EXPECT_EQ(0, fls_count(&self->srv, FLS_HOST));
}

TEST_F(retry, close_while_waiting_leaves_no_lock)
{
	struct waiter w = { .fd = open(self->path, O_RDWR) };
	pthread_t t;

	ASSERT_LE(0, w.fd);
	ASSERT_EQ(0, pthread_create(&t, NULL, wait_for_lock, &w));
	ASSERT_TRUE(saw_poll(&self->srv));
	close(w.fd);
	ASSERT_TRUE(fls_set(&self->srv, FLS_HOST, 0, 9, F_UNLCK));
	pthread_join(t, NULL);
	EXPECT_EQ(EBADF, w.res);
	EXPECT_EQ(0, fls_count(&self->srv, FLS_HOST));
}

TEST_HARNESS_MAIN
