/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A minimal 9P2000.L server for v9fs selftests. It serves one directory with
 * one regular file, "f", over a pair of pipes that the kernel uses with
 * trans=fd, and keeps a POSIX lock table with the rules of a server that
 * takes real host locks: a conflicting Tlock is answered BLOCKED, never
 * waited for.
 */
#ifndef __SELFTEST_9P_SERVER_H__
#define __SELFTEST_9P_SERVER_H__

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#define P9_LOCK_RDLCK	0
#define P9_LOCK_WRLCK	1
#define P9_LOCK_UNLCK	2

#define P9_LOCK_SUCCESS	0
#define P9_LOCK_BLOCKED	1
#define P9_LOCK_ERROR	2
#define P9_LOCK_GRACE	3

#define P9_LOCK_FLAGS_BLOCK	1

#define P9SRV_EOF	INT64_MAX

/* Owners below zero are host processes, which the tests control directly. */
#define P9SRV_HOST	(-1)

/* A hook result that lets the server handle the Tlock itself. */
#define P9SRV_PASS	(-100000)

struct p9srv_range {
	int32_t owner;
	uint8_t type;
	int64_t start;
	int64_t end;
};

struct p9srv_tlock {
	uint32_t fid;
	uint8_t type;
	uint32_t flags;
	int64_t start;
	int64_t end;
	int32_t proc_id;
	uint8_t status;
};

/*
 * Called for every Tlock before the server handles it, without the server's
 * mutex. It may sleep. It returns P9SRV_PASS to let the server handle the
 * Tlock, an Rlock status to answer with that status and leave the table
 * alone, or -errno to answer with Rlerror.
 */
typedef int (*p9srv_hook_fn)(const struct p9srv_tlock *tl, void *arg);

struct p9srv_fid {
	uint32_t fid;
	bool file;
	bool locked;
};

struct p9srv {
	int kfd_read;		/* the kernel reads from this end */
	int kfd_write;		/* the kernel writes to this end */
	int in_fd;
	int out_fd;
	int stop_fd[2];
	pthread_t thread;
	bool running;

	pthread_mutex_t mu;
	pthread_cond_t cond;
	struct p9srv_range *ranges;
	int nranges;
	int cap;
	struct p9srv_fid *fids;
	int nfids;
	int fids_cap;
	unsigned long ntlock;
	unsigned long ngetlock;
	struct p9srv_tlock last;

	p9srv_hook_fn hook;
	void *hook_arg;
};

int p9srv_start(struct p9srv *s);
void p9srv_stop(struct p9srv *s);
/* Mount the server on @dir; @extra_opts is appended to the mount options. */
int p9srv_mount(struct p9srv *s, const char *dir, const char *extra_opts);

/* Change the table as @owner, as a host process would. */
bool p9srv_set(struct p9srv *s, int32_t owner, int64_t start, int64_t end,
	       uint8_t type);
void p9srv_set_hook(struct p9srv *s, p9srv_hook_fn hook, void *arg);

/*
 * Copy the ranges of @owner, or of every guest owner (above zero) if @owner
 * is 0, sorted by owner and start. Returns the number of ranges.
 */
int p9srv_ranges(struct p9srv *s, int32_t owner, struct p9srv_range *out,
		 int max);
unsigned long p9srv_ntlock(struct p9srv *s);
unsigned long p9srv_ngetlock(struct p9srv *s);
struct p9srv_tlock p9srv_last(struct p9srv *s);
/* Wait up to @ms until the server has seen more than @n Tlocks. */
bool p9srv_wait_tlocks(struct p9srv *s, unsigned long n, int ms);

#endif /* __SELFTEST_9P_SERVER_H__ */
