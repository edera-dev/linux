// SPDX-License-Identifier: GPL-2.0
/*
 * A POSIX lock that the server grants after its descriptor was closed must
 * not stay on the server: the kernel keeps no record of a FUSE lock, so only
 * an unlock on the server releases it. That unlock must cover the request
 * only, and leave a lock that the owner took after the close.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>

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

struct req {
	int fd;
	int res;
};

static void *write_lock(void *arg)
{
	struct req *r = arg;

	r->res = lk(r->fd, F_SETLK, F_WRLCK, 0, 10);
	return NULL;
}

FIXTURE(fuselock) {
	struct fls srv;
	char dir[64];
	char path[80];
};

FIXTURE_SETUP(fuselock)
{
	if (geteuid() != 0)
		SKIP(return, "mounting fuse needs root");
	strcpy(self->dir, "/tmp/fuse_lock_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/f", self->dir);
	if (fls_mount(&self->srv, self->dir, 0)) {
		rmdir(self->dir);
		SKIP(return, "fuse is not available: %s", strerror(errno));
	}
}

FIXTURE_TEARDOWN(fuselock)
{
	if (!self->srv.running)
		return;
	fls_stop(&self->srv, self->dir);
	rmdir(self->dir);
}

TEST_F(fuselock, close_during_granted_lock_unlocks_on_server)
{
	unsigned long setlk, setlkw, unlock;
	struct req r = { .fd = open(self->path, O_RDWR) };
	pthread_t t;

	ASSERT_LE(0, r.fd);
	fls_hold_next(&self->srv);
	ASSERT_EQ(0, pthread_create(&t, NULL, write_lock, &r));
	ASSERT_TRUE(fls_wait_held(&self->srv, 5000));
	close(r.fd);
	fls_release(&self->srv);
	pthread_join(t, NULL);

	EXPECT_EQ(EBADF, r.res);
	fls_counters(&self->srv, &setlk, &setlkw, &unlock);
	EXPECT_LE(1, unlock);
	EXPECT_EQ(0, fls_count(&self->srv, FLS_HOST));
}

TEST_F(fuselock, close_race_keeps_a_lock_taken_after_the_close)
{
	struct req r = { .fd = open(self->path, O_RDWR) };
	pthread_t t;
	int fd2;

	ASSERT_LE(0, r.fd);
	fls_hold_next(&self->srv);
	ASSERT_EQ(0, pthread_create(&t, NULL, write_lock, &r));
	ASSERT_TRUE(fls_wait_held(&self->srv, 5000));
	close(r.fd);
	fd2 = open(self->path, O_RDWR);
	ASSERT_LE(0, fd2);
	EXPECT_EQ(0, lk(fd2, F_SETLK, F_WRLCK, 100, 10));
	fls_release(&self->srv);
	pthread_join(t, NULL);

	EXPECT_EQ(EBADF, r.res);
	EXPECT_EQ(1, fls_count(&self->srv, FLS_HOST));
	/* The lock taken after the close is still the owner's. */
	EXPECT_EQ(0, lk(fd2, F_SETLK, F_UNLCK, 100, 10));
	EXPECT_EQ(0, fls_count(&self->srv, FLS_HOST));
	close(fd2);
}

TEST_HARNESS_MAIN
