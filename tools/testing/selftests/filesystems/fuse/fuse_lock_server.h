/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A raw /dev/fuse server for POSIX lock tests. It serves one regular file,
 * "f", keeps the lock table itself (FUSE_POSIX_LOCKS), never waits in
 * FUSE_SETLKW, and can hold back the answer to one FUSE_SETLK so that a test
 * can race a close against it.
 */
#ifndef __SELFTEST_FUSE_LOCK_SERVER_H__
#define __SELFTEST_FUSE_LOCK_SERVER_H__

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <linux/fuse.h>

/* The owner of the locks that a test takes as a host process. */
#define FLS_HOST	(~0ULL)
#define FLS_EOF		INT64_MAX

struct fls_range {
	uint64_t owner;
	uint32_t type;
	int64_t start;
	int64_t end;
};

struct fls {
	int fd;
	uint64_t init_flags;
	pthread_t thread;
	bool running;

	pthread_mutex_t mu;
	pthread_cond_t cond;
	struct fls_range ranges[256];
	int nranges;
	unsigned long nsetlk;
	unsigned long nsetlkw;
	unsigned long nunlock;

	/* Hold back the next lock request (not an unlock) until released. */
	bool hold_next;
	bool holding;
	uint64_t held_unique;
	struct fuse_lk_in held_in;
	uint32_t held_opcode;
};

/* Mount on @dir; @init_flags are added to the server's INIT answer. */
int fls_mount(struct fls *s, const char *dir, uint64_t init_flags);
void fls_stop(struct fls *s, const char *dir);

bool fls_set(struct fls *s, uint64_t owner, int64_t start, int64_t end,
	     uint32_t type);
/* The number of ranges held by @owner, or by every owner but the host. */
int fls_count(struct fls *s, uint64_t owner);
void fls_counters(struct fls *s, unsigned long *setlk, unsigned long *setlkw,
		  unsigned long *unlock);

void fls_hold_next(struct fls *s);
/* Wait up to @ms for the held request; returns false on timeout. */
bool fls_wait_held(struct fls *s, int ms);
/* Answer the held request as the table decides. */
void fls_release(struct fls *s);

#endif /* __SELFTEST_FUSE_LOCK_SERVER_H__ */
