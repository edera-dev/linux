// SPDX-License-Identifier: GPL-2.0
/*
 * A minimal 9P2000.L server for v9fs lock selftests; see p9_server.h.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>

#include "p9_server.h"

#define P9_RLERROR	7
#define P9_TSTATFS	8
#define P9_TLOPEN	12
#define P9_TGETATTR	24
#define P9_TLOCK	52
#define P9_TGETLOCK	54
#define P9_TVERSION	100
#define P9_TATTACH	104
#define P9_TFLUSH	108
#define P9_TWALK	110
#define P9_TCLUNK	120
#define P9_TREMOVE	122

#define P9SRV_MSIZE	65536
#define ROOT_PATH	1
#define FILE_PATH	2

struct buf {
	uint8_t *p;
	size_t len;
	size_t off;
	bool bad;
};

static uint64_t get(struct buf *b, int n)
{
	uint64_t v = 0;
	int i;

	if (b->off + n > b->len) {
		b->bad = true;
		return 0;
	}
	for (i = 0; i < n; i++)
		v |= (uint64_t)b->p[b->off + i] << (8 * i);
	b->off += n;
	return v;
}

static void skip_str(struct buf *b)
{
	uint16_t n = get(b, 2);

	if (b->off + n > b->len)
		b->bad = true;
	else
		b->off += n;
}

static void put(struct buf *b, uint64_t v, int n)
{
	int i;

	for (i = 0; i < n; i++)
		b->p[b->off++] = v >> (8 * i);
}

static void put_qid(struct buf *b, bool dir)
{
	put(b, dir ? 0x80 : 0, 1);
	put(b, 0, 4);
	put(b, dir ? ROOT_PATH : FILE_PATH, 8);
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n) {
		ssize_t r = write(fd, p, n);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += r;
		n -= r;
	}
	return 0;
}

/* Returns 1 on a full read, 0 on EOF or stop, -1 on error. */
static int read_all(struct p9srv *s, uint8_t *p, size_t n)
{
	struct pollfd pfd[2] = {
		{ .fd = s->in_fd, .events = POLLIN },
		{ .fd = s->stop_fd[0], .events = POLLIN },
	};

	while (n) {
		ssize_t r;

		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pfd[1].revents)
			return 0;
		r = read(s->in_fd, p, n);
		if (r == 0)
			return 0;
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -1;
		}
		p += r;
		n -= r;
	}
	return 1;
}

static bool overlaps(const struct p9srv_range *r, int64_t start, int64_t end)
{
	return r->start <= end && r->end >= start;
}

static int range_cmp(const void *a, const void *b)
{
	const struct p9srv_range *x = a, *y = b;

	if (x->owner != y->owner)
		return x->owner < y->owner ? -1 : 1;
	if (x->start != y->start)
		return x->start < y->start ? -1 : 1;
	return 0;
}

static void push(struct p9srv *s, struct p9srv_range r)
{
	if (s->nranges == s->cap) {
		s->cap = s->cap ? 2 * s->cap : 64;
		s->ranges = realloc(s->ranges, s->cap * sizeof(*s->ranges));
		if (!s->ranges)
			abort();
	}
	s->ranges[s->nranges++] = r;
}

/* Called with s->mu held. */
static bool conflicts(struct p9srv *s, int32_t owner, int64_t start,
		      int64_t end, uint8_t type)
{
	int i;

	for (i = 0; i < s->nranges; i++) {
		struct p9srv_range *r = &s->ranges[i];

		if (r->owner != owner && overlaps(r, start, end) &&
		    (type == P9_LOCK_WRLCK || r->type == P9_LOCK_WRLCK))
			return true;
	}
	return false;
}

/* Called with s->mu held; the same rules as posix_lock_inode(). */
static void apply(struct p9srv *s, int32_t owner, int64_t start, int64_t end,
		  uint8_t type)
{
	struct p9srv_range *old = s->ranges;
	int i, n = s->nranges, out;

	s->ranges = NULL;
	s->nranges = 0;
	s->cap = 0;
	for (i = 0; i < n; i++) {
		struct p9srv_range r = old[i];

		if (r.owner != owner || !overlaps(&r, start, end)) {
			push(s, r);
			continue;
		}
		if (r.start < start) {
			struct p9srv_range left = r;

			left.end = start - 1;
			push(s, left);
		}
		if (r.end > end) {
			struct p9srv_range right = r;

			right.start = end + 1;
			push(s, right);
		}
	}
	free(old);
	if (type != P9_LOCK_UNLCK)
		push(s, (struct p9srv_range){ owner, type, start, end });

	qsort(s->ranges, s->nranges, sizeof(*s->ranges), range_cmp);
	out = 0;
	for (i = 0; i < s->nranges; i++) {
		struct p9srv_range *m = out ? &s->ranges[out - 1] : NULL;
		struct p9srv_range r = s->ranges[i];

		if (m && m->owner == r.owner && m->type == r.type &&
		    (m->end == P9SRV_EOF || m->end + 1 >= r.start)) {
			if (r.end > m->end)
				m->end = r.end;
			continue;
		}
		s->ranges[out++] = r;
	}
	s->nranges = out;
}

static bool set_locked(struct p9srv *s, int32_t owner, int64_t start,
		       int64_t end, uint8_t type)
{
	if (type != P9_LOCK_UNLCK && conflicts(s, owner, start, end, type))
		return false;
	apply(s, owner, start, end, type);
	return true;
}

bool p9srv_set(struct p9srv *s, int32_t owner, int64_t start, int64_t end,
	       uint8_t type)
{
	bool ok;

	pthread_mutex_lock(&s->mu);
	ok = set_locked(s, owner, start, end, type);
	pthread_mutex_unlock(&s->mu);
	return ok;
}

void p9srv_set_hook(struct p9srv *s, p9srv_hook_fn hook, void *arg)
{
	pthread_mutex_lock(&s->mu);
	s->hook = hook;
	s->hook_arg = arg;
	pthread_mutex_unlock(&s->mu);
}

int p9srv_ranges(struct p9srv *s, int32_t owner, struct p9srv_range *out,
		 int max)
{
	int i, n = 0;

	pthread_mutex_lock(&s->mu);
	for (i = 0; i < s->nranges; i++) {
		struct p9srv_range *r = &s->ranges[i];

		if (owner ? r->owner != owner : r->owner <= 0)
			continue;
		if (n < max)
			out[n] = *r;
		n++;
	}
	pthread_mutex_unlock(&s->mu);
	return n;
}

unsigned long p9srv_ntlock(struct p9srv *s)
{
	unsigned long n;

	pthread_mutex_lock(&s->mu);
	n = s->ntlock;
	pthread_mutex_unlock(&s->mu);
	return n;
}

unsigned long p9srv_ngetlock(struct p9srv *s)
{
	unsigned long n;

	pthread_mutex_lock(&s->mu);
	n = s->ngetlock;
	pthread_mutex_unlock(&s->mu);
	return n;
}

struct p9srv_tlock p9srv_last(struct p9srv *s)
{
	struct p9srv_tlock tl;

	pthread_mutex_lock(&s->mu);
	tl = s->last;
	pthread_mutex_unlock(&s->mu);
	return tl;
}

bool p9srv_wait_tlocks(struct p9srv *s, unsigned long n, int ms)
{
	struct timespec ts;
	bool ok;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&s->mu);
	while (s->ntlock <= n)
		if (pthread_cond_timedwait(&s->cond, &s->mu, &ts))
			break;
	ok = s->ntlock > n;
	pthread_mutex_unlock(&s->mu);
	return ok;
}

/* Called with s->mu held. */
static struct p9srv_fid *find_fid(struct p9srv *s, uint32_t fid)
{
	int i;

	for (i = 0; i < s->nfids; i++)
		if (s->fids[i].fid == fid)
			return &s->fids[i];
	return NULL;
}

/* Called with s->mu held. */
static void add_fid(struct p9srv *s, uint32_t fid, bool file)
{
	struct p9srv_fid *f = find_fid(s, fid);

	if (!f) {
		if (s->nfids == s->fids_cap) {
			s->fids_cap = s->fids_cap ? 2 * s->fids_cap : 64;
			s->fids = realloc(s->fids,
					  s->fids_cap * sizeof(*s->fids));
			if (!s->fids)
				abort();
		}
		f = &s->fids[s->nfids++];
	}
	*f = (struct p9srv_fid){ .fid = fid, .file = file };
}

/*
 * Called with s->mu held. A host process loses its POSIX locks when it
 * closes any descriptor of the file, so a backend that keeps one descriptor
 * per locking fid drops them all when the last of those is clunked.
 */
static void del_fid(struct p9srv *s, uint32_t fid)
{
	struct p9srv_fid *f = find_fid(s, fid);
	int i, out = 0;

	if (!f)
		return;
	*f = s->fids[--s->nfids];
	for (i = 0; i < s->nfids; i++)
		if (s->fids[i].locked)
			return;
	for (i = 0; i < s->nranges; i++)
		if (s->ranges[i].owner <= 0)
			s->ranges[out++] = s->ranges[i];
	s->nranges = out;
}

static int64_t end_of(uint64_t start, uint64_t len)
{
	if (len == 0 || start + len - 1 >= (uint64_t)P9SRV_EOF)
		return P9SRV_EOF;
	return start + len - 1;
}

static uint64_t len_of(int64_t start, int64_t end)
{
	return end == P9SRV_EOF ? 0 : end - start + 1;
}

/* Returns the reply id, or 0 for an Rlerror with *err set. */
static int handle_tlock(struct p9srv *s, struct buf *in, struct buf *out,
			uint32_t *err)
{
	struct p9srv_tlock tl;
	p9srv_hook_fn hook;
	void *arg;
	uint64_t len;
	int res;

	tl.fid = get(in, 4);
	tl.type = get(in, 1);
	tl.flags = get(in, 4);
	tl.start = get(in, 8);
	len = get(in, 8);
	tl.proc_id = get(in, 4);
	skip_str(in);
	if (in->bad) {
		*err = EINVAL;
		return 0;
	}
	tl.end = end_of(tl.start, len);
	tl.status = P9_LOCK_ERROR;

	pthread_mutex_lock(&s->mu);
	hook = s->hook;
	arg = s->hook_arg;
	pthread_mutex_unlock(&s->mu);
	res = hook ? hook(&tl, arg) : P9SRV_PASS;

	pthread_mutex_lock(&s->mu);
	if (res == P9SRV_PASS) {
		struct p9srv_fid *f = find_fid(s, tl.fid);

		if (!f || !f->file) {
			res = -EBADF;
		} else if (tl.type > P9_LOCK_UNLCK) {
			res = -EINVAL;
		} else {
			f->locked = true;
			res = set_locked(s, tl.proc_id, tl.start, tl.end,
					 tl.type) ?
				P9_LOCK_SUCCESS : P9_LOCK_BLOCKED;
		}
	}
	tl.status = res < 0 ? P9_LOCK_ERROR : res;
	s->last = tl;
	s->ntlock++;
	pthread_cond_broadcast(&s->cond);
	pthread_mutex_unlock(&s->mu);

	if (res < 0) {
		*err = -res;
		return 0;
	}
	put(out, res, 1);
	return P9_TLOCK + 1;
}

static int handle_tgetlock(struct p9srv *s, struct buf *in, struct buf *out)
{
	uint8_t type;
	int64_t start, end;
	int32_t proc_id;
	uint16_t idlen;
	size_t idoff;
	int i;

	get(in, 4);
	type = get(in, 1);
	start = get(in, 8);
	end = end_of(start, get(in, 8));
	proc_id = get(in, 4);
	idoff = in->off;
	idlen = get(in, 2);
	if (in->bad || idoff + 2 + idlen > in->len)
		return -1;

	pthread_mutex_lock(&s->mu);
	s->ngetlock++;
	/* A server can only test an unlock as the strongest lock. */
	if (type == P9_LOCK_UNLCK)
		type = P9_LOCK_WRLCK;
	for (i = 0; i < s->nranges; i++) {
		struct p9srv_range *r = &s->ranges[i];

		if (r->owner != proc_id && overlaps(r, start, end) &&
		    (type == P9_LOCK_WRLCK || r->type == P9_LOCK_WRLCK))
			break;
	}
	if (i < s->nranges) {
		struct p9srv_range r = s->ranges[i];

		put(out, r.type, 1);
		put(out, r.start, 8);
		put(out, len_of(r.start, r.end), 8);
		put(out, 0, 4);
	} else {
		put(out, P9_LOCK_UNLCK, 1);
		put(out, start, 8);
		put(out, len_of(start, end), 8);
		put(out, proc_id, 4);
	}
	pthread_mutex_unlock(&s->mu);
	memcpy(out->p + out->off, in->p + idoff, 2 + idlen);
	out->off += 2 + idlen;
	return P9_TGETLOCK + 1;
}

/* Returns the reply id, or 0 for an Rlerror with *err set. */
static int handle(struct p9srv *s, int id, struct buf *in, struct buf *out,
		  uint32_t *err)
{
	struct p9srv_fid *f;
	uint32_t fid, newfid;
	uint16_t nwname, i;
	bool file;
	int ret;

	*err = EOPNOTSUPP;
	switch (id) {
	case P9_TVERSION: {
		uint32_t msize = get(in, 4);

		put(out, msize < P9SRV_MSIZE ? msize : P9SRV_MSIZE, 4);
		put(out, 8, 2);
		memcpy(out->p + out->off, "9P2000.L", 8);
		out->off += 8;
		return id + 1;
	}
	case P9_TATTACH:
		fid = get(in, 4);
		pthread_mutex_lock(&s->mu);
		add_fid(s, fid, false);
		pthread_mutex_unlock(&s->mu);
		put_qid(out, true);
		return id + 1;
	case P9_TWALK:
		fid = get(in, 4);
		newfid = get(in, 4);
		nwname = get(in, 2);
		pthread_mutex_lock(&s->mu);
		f = find_fid(s, fid);
		if (!f) {
			pthread_mutex_unlock(&s->mu);
			*err = EBADF;
			return 0;
		}
		file = f->file;
		put(out, nwname, 2);
		for (i = 0; i < nwname; i++) {
			uint16_t n = get(in, 2);

			if (in->bad || in->off + n > in->len || file ||
			    n != 1 || in->p[in->off] != 'f') {
				pthread_mutex_unlock(&s->mu);
				*err = ENOENT;
				return 0;
			}
			in->off += n;
			file = true;
			put_qid(out, false);
		}
		add_fid(s, newfid, file);
		pthread_mutex_unlock(&s->mu);
		return id + 1;
	case P9_TGETATTR:
		fid = get(in, 4);
		pthread_mutex_lock(&s->mu);
		f = find_fid(s, fid);
		file = f && f->file;
		pthread_mutex_unlock(&s->mu);
		if (!f) {
			*err = EBADF;
			return 0;
		}
		put(out, 0x7ff, 8);
		put_qid(out, !file);
		put(out, file ? 0100666 : 040777, 4);
		put(out, 0, 4);
		put(out, 0, 4);
		put(out, 1, 8);		/* nlink */
		put(out, 0, 8);		/* rdev */
		put(out, 4096, 8);	/* size */
		put(out, 4096, 8);	/* blksize */
		put(out, 8, 8);		/* blocks */
		for (i = 0; i < 10; i++)
			put(out, 0, 8);
		return id + 1;
	case P9_TLOPEN:
		fid = get(in, 4);
		pthread_mutex_lock(&s->mu);
		f = find_fid(s, fid);
		file = f && f->file;
		pthread_mutex_unlock(&s->mu);
		if (!f) {
			*err = EBADF;
			return 0;
		}
		put_qid(out, !file);
		put(out, 0, 4);
		return id + 1;
	case P9_TCLUNK:
	case P9_TREMOVE:
		fid = get(in, 4);
		pthread_mutex_lock(&s->mu);
		del_fid(s, fid);
		pthread_mutex_unlock(&s->mu);
		return P9_TCLUNK + 1;
	case P9_TFLUSH:
		/* Requests are answered in order, so the old one is done. */
		return id + 1;
	case P9_TSTATFS:
		put(out, 0x01021997, 4);
		put(out, 4096, 4);
		for (i = 0; i < 6; i++)
			put(out, 0, 8);
		put(out, 255, 4);
		return id + 1;
	case P9_TLOCK:
		return handle_tlock(s, in, out, err);
	case P9_TGETLOCK:
		ret = handle_tgetlock(s, in, out);
		if (ret < 0) {
			*err = EINVAL;
			return 0;
		}
		return ret;
	}
	return 0;
}

static void *serve(void *arg)
{
	static uint8_t inb[P9SRV_MSIZE], outb[P9SRV_MSIZE];
	struct p9srv *s = arg;

	for (;;) {
		struct buf in = { .p = inb }, out = { .p = outb };
		uint32_t size, err;
		uint16_t tag;
		int id, rid;

		if (read_all(s, inb, 4) <= 0)
			break;
		size = inb[0] | inb[1] << 8 | inb[2] << 16 | (uint32_t)inb[3] << 24;
		if (size < 7 || size > sizeof(inb))
			break;
		if (read_all(s, inb + 4, size - 4) <= 0)
			break;
		in.len = size;
		in.off = 4;
		id = get(&in, 1);
		tag = get(&in, 2);

		out.off = 7;
		rid = handle(s, id, &in, &out, &err);
		if (!rid) {
			out.off = 7;
			put(&out, err, 4);
			rid = P9_RLERROR;
		}
		size = out.off;
		out.off = 0;
		put(&out, size, 4);
		put(&out, rid, 1);
		put(&out, tag, 2);
		if (write_all(s->out_fd, outb, size))
			break;
	}
	return NULL;
}

int p9srv_start(struct p9srv *s)
{
	int to_kernel[2], from_kernel[2];

	memset(s, 0, sizeof(*s));
	if (pipe2(to_kernel, O_CLOEXEC))
		return -1;
	if (pipe2(from_kernel, O_CLOEXEC))
		return -1;
	if (pipe2(s->stop_fd, O_CLOEXEC))
		return -1;
	s->kfd_read = to_kernel[0];
	s->out_fd = to_kernel[1];
	s->in_fd = from_kernel[0];
	s->kfd_write = from_kernel[1];
	pthread_mutex_init(&s->mu, NULL);
	pthread_cond_init(&s->cond, NULL);
	if (pthread_create(&s->thread, NULL, serve, s))
		return -1;
	s->running = true;
	return 0;
}

int p9srv_mount(struct p9srv *s, const char *dir, const char *extra_opts)
{
	char opts[256];
	int ret;

	snprintf(opts, sizeof(opts),
		 "trans=fd,rfdno=%d,wfdno=%d,version=9p2000.L,access=any,cache=none%s%s",
		 s->kfd_read, s->kfd_write, extra_opts ? "," : "",
		 extra_opts ? extra_opts : "");
	ret = mount("p9srv", dir, "9p", 0, opts);
	/* The kernel holds its own references to these ends now. */
	close(s->kfd_read);
	close(s->kfd_write);
	s->kfd_read = -1;
	s->kfd_write = -1;
	return ret;
}

void p9srv_stop(struct p9srv *s)
{
	if (!s->running)
		return;
	if (write(s->stop_fd[1], "x", 1) != 1)
		pthread_cancel(s->thread);
	pthread_join(s->thread, NULL);
	close(s->stop_fd[0]);
	close(s->stop_fd[1]);
	close(s->in_fd);
	close(s->out_fd);
	if (s->kfd_read >= 0)
		close(s->kfd_read);
	if (s->kfd_write >= 0)
		close(s->kfd_write);
	free(s->ranges);
	free(s->fids);
	s->running = false;
}
