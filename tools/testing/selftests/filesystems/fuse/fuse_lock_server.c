// SPDX-License-Identifier: GPL-2.0
/*
 * A raw /dev/fuse server for POSIX lock tests; see fuse_lock_server.h.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "fuse_lock_server.h"

#define ROOT_ID		1
#define FILE_ID		2
#define MAX_WRITE	65536

static void reply(struct fls *s, uint64_t unique, int error, const void *data,
		  size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + len,
		.error = error,
		.unique = unique,
	};
	struct iovec iov[2] = {
		{ &oh, sizeof(oh) },
		{ (void *)data, len },
	};

	if (writev(s->fd, iov, data ? 2 : 1) < 0 && errno != ENOENT)
		fprintf(stderr, "fuse server: writev: %s\n", strerror(errno));
}

static void fill_attr(struct fuse_attr *a, uint64_t ino)
{
	memset(a, 0, sizeof(*a));
	a->ino = ino;
	a->mode = ino == ROOT_ID ? S_IFDIR | 0777 : S_IFREG | 0666;
	a->nlink = 1;
	a->size = 4096;
	a->blksize = 4096;
}

static bool overlaps(const struct fls_range *r, int64_t start, int64_t end)
{
	return r->start <= end && r->end >= start;
}

/* Called with s->mu held. */
static const struct fls_range *conflict(struct fls *s, uint64_t owner,
					int64_t start, int64_t end,
					uint32_t type)
{
	int i;

	for (i = 0; i < s->nranges; i++) {
		const struct fls_range *r = &s->ranges[i];

		if (r->owner != owner && overlaps(r, start, end) &&
		    (type == F_WRLCK || r->type == F_WRLCK))
			return r;
	}
	return NULL;
}

/* Called with s->mu held. Adjacent ranges are not merged. */
static bool set_locked(struct fls *s, uint64_t owner, int64_t start,
		       int64_t end, uint32_t type)
{
	struct fls_range keep[256];
	int i, n = 0;

	if (type != F_UNLCK && conflict(s, owner, start, end, type))
		return false;
	for (i = 0; i < s->nranges; i++) {
		struct fls_range r = s->ranges[i];

		if (r.owner != owner || !overlaps(&r, start, end)) {
			keep[n++] = r;
			continue;
		}
		if (r.start < start && n < 255) {
			keep[n] = r;
			keep[n++].end = start - 1;
		}
		if (r.end > end && n < 255) {
			keep[n] = r;
			keep[n++].start = end + 1;
		}
	}
	if (type != F_UNLCK && n < 256)
		keep[n++] = (struct fls_range){ owner, type, start, end };
	memcpy(s->ranges, keep, n * sizeof(keep[0]));
	s->nranges = n;
	return true;
}

bool fls_set(struct fls *s, uint64_t owner, int64_t start, int64_t end,
	     uint32_t type)
{
	bool ok;

	pthread_mutex_lock(&s->mu);
	ok = set_locked(s, owner, start, end, type);
	pthread_mutex_unlock(&s->mu);
	return ok;
}

int fls_count(struct fls *s, uint64_t owner)
{
	int i, n = 0;

	pthread_mutex_lock(&s->mu);
	for (i = 0; i < s->nranges; i++)
		if (owner == FLS_HOST ? s->ranges[i].owner != FLS_HOST :
					s->ranges[i].owner == owner)
			n++;
	pthread_mutex_unlock(&s->mu);
	return n;
}

void fls_counters(struct fls *s, unsigned long *setlk, unsigned long *setlkw,
		  unsigned long *unlock)
{
	pthread_mutex_lock(&s->mu);
	*setlk = s->nsetlk;
	*setlkw = s->nsetlkw;
	*unlock = s->nunlock;
	pthread_mutex_unlock(&s->mu);
}

/* Called with s->mu held. Answers a lock request as the table decides. */
static void answer_lock(struct fls *s, uint32_t opcode, uint64_t unique,
			const struct fuse_lk_in *in)
{
	int64_t end = in->lk.end > (uint64_t)FLS_EOF ? FLS_EOF : in->lk.end;
	int err = 0;

	if (!set_locked(s, in->owner, in->lk.start, end, in->lk.type)) {
		/*
		 * With FUSE_EDERA_LOCK_RETRY the server refuses to wait, and
		 * the kernel polls with FUSE_SETLK instead.
		 */
		err = opcode == FUSE_SETLKW ? -EOPNOTSUPP : -EAGAIN;
	}
	reply(s, unique, err, NULL, 0);
}

static void handle_lock(struct fls *s, struct fuse_in_header *ih)
{
	struct fuse_lk_in *in = (void *)(ih + 1);

	pthread_mutex_lock(&s->mu);
	if (in->lk.type == F_UNLCK)
		s->nunlock++;
	else if (ih->opcode == FUSE_SETLKW)
		s->nsetlkw++;
	else
		s->nsetlk++;
	if (s->hold_next && in->lk.type != F_UNLCK) {
		s->hold_next = false;
		s->holding = true;
		s->held_unique = ih->unique;
		s->held_in = *in;
		s->held_opcode = ih->opcode;
		pthread_cond_broadcast(&s->cond);
	} else {
		answer_lock(s, ih->opcode, ih->unique, in);
	}
	pthread_mutex_unlock(&s->mu);
}

static void handle_getlk(struct fls *s, struct fuse_in_header *ih)
{
	struct fuse_lk_in *in = (void *)(ih + 1);
	struct fuse_lk_out out = {};
	const struct fls_range *r;
	int64_t end = in->lk.end > (uint64_t)FLS_EOF ? FLS_EOF : in->lk.end;

	pthread_mutex_lock(&s->mu);
	r = conflict(s, in->owner, in->lk.start, end, in->lk.type);
	if (r) {
		out.lk.type = r->type;
		out.lk.start = r->start;
		out.lk.end = r->end;
	} else {
		out.lk.type = F_UNLCK;
	}
	pthread_mutex_unlock(&s->mu);
	reply(s, ih->unique, 0, &out, sizeof(out));
}

static void *serve(void *arg)
{
	static char buf[MAX_WRITE + 4096];
	struct fls *s = arg;

	for (;;) {
		ssize_t n = read(s->fd, buf, sizeof(buf));
		struct fuse_in_header *ih = (void *)buf;

		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			break;	/* the connection is gone */
		}
		if (n < (ssize_t)sizeof(*ih))
			continue;

		switch (ih->opcode) {
		case FUSE_INIT: {
			struct fuse_init_in *in = (void *)(ih + 1);
			struct fuse_init_out out = {};
			uint64_t flags = FUSE_INIT_EXT | FUSE_POSIX_LOCKS |
					 s->init_flags;

			out.major = FUSE_KERNEL_VERSION;
			out.minor = FUSE_KERNEL_MINOR_VERSION;
			out.max_readahead = in->max_readahead;
			out.max_write = MAX_WRITE;
			out.max_background = 16;
			out.congestion_threshold = 12;
			out.flags = flags;
			out.flags2 = flags >> 32;
			reply(s, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_LOOKUP: {
			struct fuse_entry_out out = {};

			if (ih->nodeid != ROOT_ID || strcmp((char *)(ih + 1), "f")) {
				reply(s, ih->unique, -ENOENT, NULL, 0);
				break;
			}
			out.nodeid = FILE_ID;
			out.entry_valid = 60;
			out.attr_valid = 60;
			fill_attr(&out.attr, FILE_ID);
			reply(s, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_GETATTR: {
			struct fuse_attr_out out = { .attr_valid = 60 };

			fill_attr(&out.attr, ih->nodeid);
			reply(s, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_OPEN: {
			struct fuse_open_out out = { .fh = 1 };

			reply(s, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_FLUSH: {
			struct fuse_flush_in *in = (void *)(ih + 1);

			/* A host process loses its POSIX locks at a close. */
			fls_set(s, in->lock_owner, 0, FLS_EOF, F_UNLCK);
			reply(s, ih->unique, 0, NULL, 0);
			break;
		}
		case FUSE_RELEASE:
			reply(s, ih->unique, 0, NULL, 0);
			break;
		case FUSE_GETLK:
			handle_getlk(s, ih);
			break;
		case FUSE_SETLK:
		case FUSE_SETLKW:
			handle_lock(s, ih);
			break;
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
		case FUSE_INTERRUPT:
			break;
		default:
			reply(s, ih->unique, -ENOSYS, NULL, 0);
			break;
		}
	}
	return NULL;
}

int fls_mount(struct fls *s, const char *dir, uint64_t init_flags)
{
	char opts[256];

	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->mu, NULL);
	pthread_cond_init(&s->cond, NULL);
	s->init_flags = init_flags;
	s->fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	if (s->fd < 0)
		return -1;
	snprintf(opts, sizeof(opts),
		 "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other",
		 s->fd);
	if (mount("fls", dir, "fuse", 0, opts)) {
		close(s->fd);
		return -1;
	}
	if (pthread_create(&s->thread, NULL, serve, s)) {
		umount2(dir, MNT_DETACH);
		close(s->fd);
		return -1;
	}
	s->running = true;
	return 0;
}

void fls_stop(struct fls *s, const char *dir)
{
	if (!s->running)
		return;
	fls_release(s);
	umount2(dir, MNT_DETACH);
	/* Abort the connection, so the server's read fails and it exits. */
	pthread_cancel(s->thread);
	pthread_join(s->thread, NULL);
	close(s->fd);
	s->running = false;
}

void fls_hold_next(struct fls *s)
{
	pthread_mutex_lock(&s->mu);
	s->hold_next = true;
	pthread_mutex_unlock(&s->mu);
}

bool fls_wait_held(struct fls *s, int ms)
{
	struct timespec ts;
	bool held;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&s->mu);
	while (!s->holding)
		if (pthread_cond_timedwait(&s->cond, &s->mu, &ts))
			break;
	held = s->holding;
	pthread_mutex_unlock(&s->mu);
	return held;
}

void fls_release(struct fls *s)
{
	pthread_mutex_lock(&s->mu);
	if (s->holding) {
		s->holding = false;
		answer_lock(s, s->held_opcode, s->held_unique, &s->held_in);
	}
	s->hold_next = false;
	pthread_mutex_unlock(&s->mu);
}
