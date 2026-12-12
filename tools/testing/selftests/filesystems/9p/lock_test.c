// SPDX-License-Identifier: GPL-2.0
/*
 * v9fs POSIX and OFD lock tests against a server that answers a conflicting
 * Tlock with BLOCKED instead of waiting, as a server that takes real host
 * locks does. Each test compares /proc/locks with the server's lock table.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/wait.h>

#include "p9_server.h"
#include "../../kselftest_harness.h"

#define MAX_LOCKS 32768

struct glock {
	char kind;		/* 'P' POSIX, 'O' OFD, 'F' flock */
	int pid;
	uint8_t type;
	int64_t start;
	int64_t end;
};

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

static void sleep_ms(int ms)
{
	usleep(ms * 1000);
}

/* Read the locks on @st's file from /proc/locks, skipping waiters. */
static int guest_locks(const struct stat *st, struct glock *out, int max)
{
	char line[256], kind[16], adv[16], type[16], end[32];
	unsigned int maj, min;
	unsigned long ino;
	long long start;
	FILE *f;
	int n = 0, pid;

	f = fopen("/proc/locks", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		struct glock g;

		if (strstr(line, "->"))
			continue;
		if (sscanf(line, "%*d: %15s %15s %15s %d %x:%x:%lu %lld %31s",
			   kind, adv, type, &pid, &maj, &min, &ino, &start,
			   end) != 9)
			continue;
		if (maj != major(st->st_dev) || min != minor(st->st_dev) ||
		    ino != st->st_ino)
			continue;
		g.kind = !strcmp(kind, "POSIX") ? 'P' :
			 !strcmp(kind, "OFDLCK") ? 'O' : 'F';
		g.pid = pid;
		g.type = !strcmp(type, "WRITE") ? P9_LOCK_WRLCK : P9_LOCK_RDLCK;
		g.start = start;
		g.end = !strcmp(end, "EOF") ? P9SRV_EOF : strtoll(end, NULL, 10);
		if (n < max)
			out[n] = g;
		n++;
	}
	fclose(f);
	return n;
}

/* The ranges of one owner, in both lists, as "type:start-end ..." */
static void describe(char *buf, size_t len, const struct stat *st,
		     struct p9srv *s, int pid)
{
	static struct glock g[64];
	static struct p9srv_range r[64];
	int ng = guest_locks(st, g, 64), nr = p9srv_ranges(s, pid, r, 64);
	size_t off = 0;
	int i;

	off += snprintf(buf + off, len - off, "guest:");
	for (i = 0; i < ng && i < 64 && off < len; i++)
		if (g[i].pid == pid)
			off += snprintf(buf + off, len - off, " %c%d:%lld-%lld",
					g[i].kind, g[i].type,
					(long long)g[i].start,
					(long long)g[i].end);
	off += snprintf(buf + off, len - off, " server:");
	for (i = 0; i < nr && i < 64 && off < len; i++)
		off += snprintf(buf + off, len - off, " %d:%lld-%lld",
				r[i].type, (long long)r[i].start,
				(long long)r[i].end);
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

/*
 * True if the guest's POSIX locks (of @pid, or of everyone if @pid is 0)
 * and the server's locks of the same owners are the same.
 */
static bool same_locks(const struct stat *st, struct p9srv *s, int pid)
{
	static struct glock g[1024];
	static struct p9srv_range a[1024], b[1024];
	int ng, na = 0, nb, i;

	ng = guest_locks(st, g, 1024);
	nb = p9srv_ranges(s, pid, b, 1024);
	if (ng < 0 || ng > 1024 || nb > 1024)
		return false;
	for (i = 0; i < ng; i++) {
		if (g[i].kind != 'P' || (pid && g[i].pid != pid))
			continue;
		a[na++] = (struct p9srv_range){ g[i].pid, g[i].type,
						g[i].start, g[i].end };
	}
	qsort(a, na, sizeof(*a), range_cmp);
	qsort(b, nb, sizeof(*b), range_cmp);
	if (na != nb)
		return false;
	for (i = 0; i < na; i++)
		if (range_cmp(&a[i], &b[i]) || a[i].type != b[i].type ||
		    a[i].end != b[i].end)
			return false;
	return true;
}

/* Give the kernel a moment to finish, then compare. */
static bool agree(const struct stat *st, struct p9srv *s, int pid)
{
	int i;

	for (i = 0; i < 40; i++) {
		if (same_locks(st, s, pid))
			return true;
		sleep_ms(50);
	}
	return false;
}

static int count_locks(const struct stat *st, int pid, char kind, int type)
{
	static struct glock g[MAX_LOCKS];
	int n = guest_locks(st, g, MAX_LOCKS), i, c = 0;

	for (i = 0; i < n && i < MAX_LOCKS; i++)
		if ((!pid || g[i].pid == pid) && g[i].kind == kind &&
		    (type < 0 || g[i].type == type))
			c++;
	return c;
}

/* A forked child that reports ints back through a pipe. */
struct child {
	pid_t pid;
	int rfd;
	int wfd;	/* the child's end, valid in the child only */
	int gofd;	/* the parent writes here to let the child go on */
	int waitfd;
};

static struct child spawn(void (*fn)(struct child *c, void *arg), void *arg)
{
	struct child c;
	int up[2], down[2];

	if (pipe(up) || pipe(down))
		abort();
	c.pid = fork();
	if (c.pid == 0) {
		close(up[0]);
		close(down[1]);
		c.wfd = up[1];
		c.waitfd = down[0];
		fn(&c, arg);
		_exit(0);
	}
	close(up[1]);
	close(down[0]);
	c.rfd = up[0];
	c.gofd = down[1];
	return c;
}

static void send_int(struct child *c, int v)
{
	if (write(c->wfd, &v, sizeof(v)) != sizeof(v))
		_exit(1);
}

/* In the child: wait until the parent calls go(). */
static void wait_go(struct child *c)
{
	char x;

	if (read(c->waitfd, &x, 1) != 1)
		_exit(1);
}

static void go(struct child *c)
{
	if (write(c->gofd, "g", 1) != 1)
		abort();
}

/* Read one int from the child, waiting up to @ms. */
static bool recv_int(struct child *c, int ms, int *v)
{
	struct pollfd pfd = { .fd = c->rfd, .events = POLLIN };

	if (poll(&pfd, 1, ms) != 1)
		return false;
	return read(c->rfd, v, sizeof(*v)) == sizeof(*v);
}

/* Wait up to @ms until the server has seen a Tlock from @pid. */
static bool saw_tlock_from(struct p9srv *s, pid_t pid, int ms)
{
	long end = now_ms() + ms;

	while (now_ms() < end) {
		if (p9srv_last(s).proc_id == pid)
			return true;
		sleep_ms(5);
	}
	return false;
}

static void reap(struct child *c)
{
	kill(c->pid, SIGKILL);
	waitpid(c->pid, NULL, 0);
	close(c->rfd);
	close(c->gofd);
}

static void on_signal(int sig)
{
}

/* Make @sig interrupt a blocking call instead of restarting it. */
static void interrupt_on(int sig)
{
	struct sigaction sa = { .sa_handler = on_signal };

	sigaction(sig, &sa, NULL);
}

FIXTURE(p9lock) {
	struct p9srv srv;
	char dir[64];
	char path[80];
	struct stat st;
};

FIXTURE_SETUP(p9lock)
{
	int fd;

	if (geteuid() != 0)
		SKIP(return, "mounting 9p needs root");
	strcpy(self->dir, "/tmp/9p_lock_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/f", self->dir);
	ASSERT_EQ(0, p9srv_start(&self->srv));
	if (p9srv_mount(&self->srv, self->dir, NULL)) {
		int err = errno;

		p9srv_stop(&self->srv);
		rmdir(self->dir);
		if (err == ENODEV)
			SKIP(return, "9p is not available");
		ASSERT_EQ(0, err);
	}
	fd = open(self->path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &self->st));
	close(fd);
}

FIXTURE_TEARDOWN(p9lock)
{
	if (!self->srv.running)
		return;
	umount2(self->dir, MNT_DETACH);
	p9srv_stop(&self->srv);
	rmdir(self->dir);
}

struct path_arg {
	const char *path;
	int arg;
};

static void wait_for_lock(struct child *c, void *arg)
{
	struct path_arg *a = arg;
	int fd = open(a->path, O_RDWR);

	if (a->arg)
		interrupt_on(SIGUSR1);
	send_int(c, lk(fd, F_SETLKW, F_WRLCK, 0, 5));
	pause();
}

/* A waiter retries soon after the conflicting lock goes, not after 30 s. */
TEST_F(p9lock, blocked_lock_is_retried_soon)
{
	struct path_arg a = { self->path, 0 };
	struct child c;
	long released;
	int r;

	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_WRLCK));
	c = spawn(wait_for_lock, &a);
	ASSERT_TRUE(saw_tlock_from(&self->srv, c.pid, 5000));
	/* Release the lock while the waiter sleeps between retries. */
	sleep_ms(300);
	ASSERT_FALSE(recv_int(&c, 0, &r));
	released = now_ms();
	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_UNLCK));
	ASSERT_TRUE(recv_int(&c, 5000, &r));
	EXPECT_EQ(0, r);
	EXPECT_GT(2000, now_ms() - released);
	EXPECT_TRUE(agree(&self->st, &self->srv, c.pid));
	reap(&c);
}

/* A signal ends a blocked F_SETLKW with EINTR, as for a local lock. */
TEST_F(p9lock, signal_ends_blocked_wait_with_eintr)
{
	struct path_arg a = { self->path, 1 };
	struct child c;
	int r;

	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_WRLCK));
	c = spawn(wait_for_lock, &a);
	ASSERT_TRUE(saw_tlock_from(&self->srv, c.pid, 5000));
	kill(c.pid, SIGUSR1);
	ASSERT_TRUE(recv_int(&c, 5000, &r));
	EXPECT_EQ(EINTR, r);
	EXPECT_TRUE(agree(&self->st, &self->srv, c.pid));
	reap(&c);
}

/* The Tlock carries the range asked for, not the one it merged into. */
TEST_F(p9lock, tlock_carries_requested_range)
{
	struct p9srv_tlock tl;
	int fd = open(self->path, O_RDWR);

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, lk(fd, F_SETLK, F_WRLCK, 0, 10));
	ASSERT_EQ(0, lk(fd, F_SETLK, F_WRLCK, 10, 10));
	tl = p9srv_last(&self->srv);
	EXPECT_EQ(P9_LOCK_WRLCK, tl.type);
	EXPECT_EQ(10, tl.start);
	EXPECT_EQ(19, tl.end);
	EXPECT_TRUE(agree(&self->st, &self->srv, getpid()));
	close(fd);
}

/* F_OFD_GETLK with F_UNLCK asks about this open file only. */
TEST_F(p9lock, ofd_getlk_unlck_is_answered_locally)
{
	struct flock fl = { .l_type = F_UNLCK, .l_whence = SEEK_SET };
	unsigned long n = p9srv_ngetlock(&self->srv);
	int fd = open(self->path, O_RDWR);

	ASSERT_LE(0, fd);
	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_WRLCK));
	ASSERT_EQ(0, fcntl(fd, F_OFD_GETLK, &fl));
	EXPECT_EQ(F_UNLCK, fl.l_type);

	ASSERT_EQ(0, lk(fd, F_OFD_SETLK, F_RDLCK, 20, 10));
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_UNLCK;
	ASSERT_EQ(0, fcntl(fd, F_OFD_GETLK, &fl));
	EXPECT_EQ(F_RDLCK, fl.l_type);
	EXPECT_EQ(20, fl.l_start);
	EXPECT_EQ(n, p9srv_ngetlock(&self->srv));
	close(fd);
}

/* A refused upgrade keeps the read lock that the owner already held. */
TEST_F(p9lock, refused_upgrade_keeps_read_lock)
{
	struct glock g[8];
	char why[512];
	int fd = open(self->path, O_RDWR), n, i, held = 0;

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, lk(fd, F_SETLK, F_RDLCK, 0, 10));
	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_RDLCK));
	EXPECT_EQ(EAGAIN, lk(fd, F_SETLK, F_WRLCK, 0, 10));
	n = guest_locks(&self->st, g, 8);
	for (i = 0; i < n && i < 8; i++)
		if (g[i].pid == getpid() && g[i].type == P9_LOCK_RDLCK &&
		    g[i].start == 0 && g[i].end == 9)
			held++;
	describe(why, sizeof(why), &self->st, &self->srv, getpid());
	EXPECT_EQ(1, held) TH_LOG("%s", why);
	EXPECT_TRUE(agree(&self->st, &self->srv, getpid())) TH_LOG("%s", why);
	close(fd);
}

struct close_arg {
	const char *path;
	bool same;
	int fd;
	struct child *c;
};

static void *close_when_told(void *arg)
{
	struct close_arg *a = arg;

	wait_go(a->c);
	close(a->fd);
	send_int(a->c, 0);
	return NULL;
}

static void lock_then_close(struct child *c, void *arg)
{
	struct close_arg *a = arg;
	int fa = open(a->path, O_RDWR), fb = open(a->path, O_RDWR);
	pthread_t t;

	a->fd = a->same ? fa : fb;
	a->c = c;
	pthread_create(&t, NULL, close_when_told, a);
	send_int(c, lk(fa, F_SETLKW, F_WRLCK, 0, 5));
	pthread_join(t, NULL);
	if (!a->same)
		close(fa);
	send_int(c, 0);
	pause();
}

/*
 * A lock granted after its descriptor, or another descriptor of the file,
 * was closed must not stay on the server or in the guest.
 */
TEST_F(p9lock, close_during_blocked_lock_leaves_no_lock)
{
	int same;

	for (same = 1; same >= 0; same--) {
		struct close_arg a = { self->path, same };
		struct child c;
		char why[512];
		int r, done;

		ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9,
				      P9_LOCK_WRLCK));
		int closed;

		c = spawn(lock_then_close, &a);
		/* Close only once the request waits behind the host lock. */
		ASSERT_TRUE(saw_tlock_from(&self->srv, c.pid, 5000));
		go(&c);
		ASSERT_TRUE(recv_int(&c, 5000, &closed));
		ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9,
				      P9_LOCK_UNLCK));
		ASSERT_TRUE(recv_int(&c, 5000, &r));
		ASSERT_TRUE(recv_int(&c, 5000, &done));
		EXPECT_EQ(same ? EBADF : 0, r);
		EXPECT_TRUE(agree(&self->st, &self->srv, c.pid));
		describe(why, sizeof(why), &self->st, &self->srv, c.pid);
		EXPECT_EQ(0, p9srv_ranges(&self->srv, c.pid, NULL, 0))
			TH_LOG("same=%d %s", same, why);
		EXPECT_EQ(0, count_locks(&self->st, c.pid, 'P', -1))
			TH_LOG("same=%d %s", same, why);
		reap(&c);
	}
}

struct dup_arg {
	const char *path;
	pthread_t main;
	int fa;
	int fd;
	struct child *c;
};

static void *close_and_lock_dup(void *arg)
{
	struct dup_arg *a = arg;

	wait_go(a->c);
	close(a->fa);
	send_int(a->c, lk(a->fd, F_SETLK, F_WRLCK, 100, 10));
	sleep_ms(200);
	pthread_kill(a->main, SIGUSR1);
	return NULL;
}

static void lock_through_dup(struct child *c, void *arg)
{
	struct dup_arg *a = arg;
	pthread_t t;

	interrupt_on(SIGUSR1);
	a->c = c;
	a->main = pthread_self();
	a->fa = open(a->path, O_RDWR);
	a->fd = dup(a->fa);
	pthread_create(&t, NULL, close_and_lock_dup, a);
	send_int(c, lk(a->fa, F_SETLKW, F_WRLCK, 0, 5) ? 1 : 0);
	pthread_join(t, NULL);
	wait_go(c);
	close(a->fd);
	send_int(c, 0);
	pause();
}

/*
 * A request that fails after its descriptor was closed must not drop a lock
 * that another thread took through a dup of that descriptor.
 */
TEST_F(p9lock, failed_request_keeps_lock_taken_through_dup)
{
	struct dup_arg a = { self->path };
	struct p9srv_range r[8];
	struct child c;
	int dup_res, res, done;
	char why[512];

	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_WRLCK));
	c = spawn(lock_through_dup, &a);
	ASSERT_TRUE(saw_tlock_from(&self->srv, c.pid, 5000));
	go(&c);
	ASSERT_TRUE(recv_int(&c, 5000, &dup_res));
	ASSERT_TRUE(recv_int(&c, 5000, &res));
	EXPECT_EQ(0, dup_res);
	EXPECT_EQ(1, res);
	EXPECT_TRUE(agree(&self->st, &self->srv, c.pid));
	describe(why, sizeof(why), &self->st, &self->srv, c.pid);
	EXPECT_EQ(1, count_locks(&self->st, c.pid, 'P', P9_LOCK_WRLCK))
		TH_LOG("%s", why);
	EXPECT_EQ(1, p9srv_ranges(&self->srv, c.pid, r, 8)) TH_LOG("%s", why);
	EXPECT_EQ(100, r[0].start);
	EXPECT_EQ(109, r[0].end);

	go(&c);
	ASSERT_TRUE(recv_int(&c, 5000, &done));
	EXPECT_TRUE(agree(&self->st, &self->srv, c.pid));
	EXPECT_EQ(0, p9srv_ranges(&self->srv, c.pid, NULL, 0));
	reap(&c);
}

static int slow_write_locks(const struct p9srv_tlock *tl, void *arg)
{
	if (tl->type == P9_LOCK_WRLCK && tl->start == 0)
		sleep_ms(200);
	return P9SRV_PASS;
}

struct two_arg {
	int fd;
	int res;
};

static void *try_write_lock(void *arg)
{
	struct two_arg *a = arg;

	a->res = lk(a->fd, F_SETLK, F_WRLCK, 0, 10);
	return NULL;
}

static void two_refused(struct child *c, void *arg)
{
	struct two_arg a = { .fd = open(arg, O_RDWR) }, b = a;
	pthread_t t1, t2;

	pthread_create(&t1, NULL, try_write_lock, &a);
	sleep_ms(50);
	pthread_create(&t2, NULL, try_write_lock, &b);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	send_int(c, a.res);
	send_int(c, b.res);
	pause();
}

/* Two threads of one owner that are both refused leave no lock. */
TEST_F(p9lock, refused_threads_leave_no_lock)
{
	struct child c;
	char why[512];
	int r1, r2;

	ASSERT_TRUE(p9srv_set(&self->srv, P9SRV_HOST, 0, 9, P9_LOCK_RDLCK));
	p9srv_set_hook(&self->srv, slow_write_locks, NULL);
	c = spawn(two_refused, self->path);
	ASSERT_TRUE(recv_int(&c, 5000, &r1));
	ASSERT_TRUE(recv_int(&c, 5000, &r2));
	EXPECT_EQ(EAGAIN, r1);
	EXPECT_EQ(EAGAIN, r2);
	describe(why, sizeof(why), &self->st, &self->srv, c.pid);
	EXPECT_EQ(0, count_locks(&self->st, c.pid, 'P', -1)) TH_LOG("%s", why);
	EXPECT_TRUE(agree(&self->st, &self->srv, c.pid)) TH_LOG("%s", why);
	p9srv_set_hook(&self->srv, NULL, NULL);
	reap(&c);
}

/* Each lock request costs one Tlock. */
TEST_F(p9lock, one_tlock_per_request)
{
	int fd = open(self->path, O_RDWR);
	unsigned long n;

	ASSERT_LE(0, fd);
	n = p9srv_ntlock(&self->srv);
	EXPECT_EQ(0, lk(fd, F_SETLK, F_WRLCK, 200, 10));
	EXPECT_EQ(n + 1, p9srv_ntlock(&self->srv));
	EXPECT_EQ(0, lk(fd, F_SETLK, F_RDLCK, 195, 20));
	EXPECT_EQ(n + 2, p9srv_ntlock(&self->srv));
	EXPECT_EQ(0, lk(fd, F_SETLK, F_UNLCK, 195, 20));
	EXPECT_EQ(n + 3, p9srv_ntlock(&self->srv));
	EXPECT_EQ(0, flock(fd, LOCK_SH));
	EXPECT_EQ(n + 4, p9srv_ntlock(&self->srv));
	EXPECT_EQ(0, flock(fd, LOCK_UN));
	EXPECT_EQ(n + 5, p9srv_ntlock(&self->srv));
	EXPECT_TRUE(agree(&self->st, &self->srv, getpid()));
	close(fd);
}

/*
 * Holds the read lock that covers the owner's pieces until the test lets it
 * go, and grants every other Tlock without the table, so that thousands of
 * pieces stay cheap.
 */
struct hold {
	pthread_mutex_t mu;
	pthread_cond_t cond;
	bool held;
	bool release;
};

static int hold_read_locks(const struct p9srv_tlock *tl, void *arg)
{
	struct hold *h = arg;

	if (tl->type != P9_LOCK_RDLCK)
		return P9_LOCK_SUCCESS;
	pthread_mutex_lock(&h->mu);
	h->held = true;
	pthread_cond_broadcast(&h->cond);
	while (!h->release)
		pthread_cond_wait(&h->cond, &h->mu);
	pthread_mutex_unlock(&h->mu);
	return P9_LOCK_BLOCKED;
}

#define PIECES 4096

static void lock_pieces_then_cover(struct child *c, void *arg)
{
	int fd = *(int *)arg, i;

	for (i = 0; i < PIECES; i++)
		if (lk(fd, F_OFD_SETLK, F_WRLCK, 2 * i, 1))
			_exit(1);
	send_int(c, 0);
	wait_go(c);
	lk(fd, F_OFD_SETLK, F_RDLCK, 0, 2 * PIECES);
	_exit(0);
}

/*
 * An OFD read lock over the owner's write locks is set up piece by piece
 * before the server answers. A task killed during that, or during the
 * Tlock, must leave the description that it shares with another process
 * with its write locks and without any of those read pieces.
 */
TEST_F_TIMEOUT(p9lock, killed_ofd_request_leaves_no_read_locks, 300)
{
	int during_raise;

	for (during_raise = 0; during_raise <= 1; during_raise++) {
		struct hold h = {
			.mu = PTHREAD_MUTEX_INITIALIZER,
			.cond = PTHREAD_COND_INITIALIZER,
		};
		int fd = open(self->path, O_RDWR), ready, rd, wr;
		struct child c;
		bool held;
		long t;

		ASSERT_LE(0, fd);
		p9srv_set_hook(&self->srv, hold_read_locks, &h);
		c = spawn(lock_pieces_then_cover, &fd);
		ASSERT_TRUE(recv_int(&c, 120000, &ready));
		ASSERT_EQ(PIECES, count_locks(&self->st, 0, 'O',
					      P9_LOCK_WRLCK));
		go(&c);
		t = now_ms();
		for (;;) {
			pthread_mutex_lock(&h.mu);
			held = h.held;
			pthread_mutex_unlock(&h.mu);
			if (held || now_ms() - t > 60000)
				break;
			if (during_raise &&
			    count_locks(&self->st, 0, 'O', P9_LOCK_RDLCK) > 1100)
				break;
			sleep_ms(during_raise ? 1 : 10);
		}
		TH_LOG("killed %s", held ? "during the Tlock" :
					   "during the raise");
		kill(c.pid, SIGKILL);
		/*
		 * Let the killed task give up on its Tlock first. Its exit
		 * then clunks the file, which needs the server back.
		 */
		sleep_ms(200);
		pthread_mutex_lock(&h.mu);
		h.release = true;
		pthread_cond_broadcast(&h.cond);
		pthread_mutex_unlock(&h.mu);
		waitpid(c.pid, NULL, 0);

		rd = count_locks(&self->st, 0, 'O', P9_LOCK_RDLCK);
		wr = count_locks(&self->st, 0, 'O', P9_LOCK_WRLCK);
		EXPECT_EQ(0, rd);
		EXPECT_EQ(PIECES, wr);
		close(fd);
		EXPECT_EQ(0, count_locks(&self->st, 0, 'O', -1));
		p9srv_set_hook(&self->srv, NULL, NULL);
		close(c.rfd);
		close(c.gofd);
	}
}

/*
 * Random POSIX lock requests from several processes, some interrupted by a
 * timer, against a server that also has host locks and sometimes fails a
 * Tlock. After each round the guest and the server must agree.
 */
#define WORKERS 4
#define ROUNDS 30

struct fault {
	unsigned int seed;
};

static int random_faults(const struct p9srv_tlock *tl, void *arg)
{
	struct fault *f = arg;
	int x = rand_r(&f->seed) % 100;

	if (rand_r(&f->seed) % 20 == 0)
		usleep(rand_r(&f->seed) % 4000);
	if (tl->type == P9_LOCK_UNLCK)
		return P9SRV_PASS;
	if (x < 3)
		return P9_LOCK_ERROR;
	if (x < 6)
		return -ENOLCK;
	if (x < 7)
		return -EIO;
	if (x < 8)
		return P9_LOCK_GRACE;
	return P9SRV_PASS;
}

struct host_arg {
	struct p9srv *srv;
	bool stop;
	unsigned int seed;
};

static void *host_locker(void *arg)
{
	static const uint8_t types[] = {
		P9_LOCK_RDLCK, P9_LOCK_WRLCK, P9_LOCK_UNLCK
	};
	struct host_arg *h = arg;

	while (!__atomic_load_n(&h->stop, __ATOMIC_RELAXED)) {
		int32_t owner = -1 - rand_r(&h->seed) % 2;
		int64_t a = rand_r(&h->seed) % 30;

		usleep(rand_r(&h->seed) % 10000);
		if (rand_r(&h->seed) % 10 < 6)
			p9srv_set(h->srv, owner, a, a + rand_r(&h->seed) % 8,
				  types[rand_r(&h->seed) % 3]);
		else
			p9srv_set(h->srv, owner, 0, P9SRV_EOF, P9_LOCK_UNLCK);
	}
	return NULL;
}

static void random_worker(struct child *c, void *arg)
{
	static const short types[] = { F_RDLCK, F_WRLCK, F_WRLCK, F_UNLCK };
	static const int lens[] = { 0, 1, 2, 3, 5, 9, 15, 30 };
	const char *path = arg;
	unsigned int seed = getpid();
	int fds[2] = { open(path, O_RDWR), open(path, O_RDWR) };

	interrupt_on(SIGALRM);
	for (;;) {
		int i;

		wait_go(c);
		for (i = 0; i < 25; i++) {
			int j = rand_r(&seed) % 2, r = rand_r(&seed) % 100;
			bool wait = rand_r(&seed) % 2;
			int a = rand_r(&seed) % 30, len = lens[rand_r(&seed) % 8];
			struct itimerval it = {};

			if (rand_r(&seed) % 10 == 0) {
				a = 0;
				len = 0;
			}
			if (wait) {
				it.it_value.tv_usec = 2000 + rand_r(&seed) % 58000;
				setitimer(ITIMER_REAL, &it, NULL);
			}
			if (r < 94) {
				lk(fds[j], wait ? F_SETLKW : F_SETLK,
				   types[rand_r(&seed) % 4], a, len);
			} else {
				close(fds[j]);
				fds[j] = open(path, O_RDWR);
			}
			memset(&it, 0, sizeof(it));
			setitimer(ITIMER_REAL, &it, NULL);
		}
		send_int(c, 0);
	}
}

static void random_rounds(struct __test_metadata *_metadata,
			  FIXTURE_DATA(p9lock) *self, bool kill_some)
{
	struct host_arg h = { .srv = &self->srv, .seed = 1 };
	struct fault f = { .seed = 2 };
	struct child w[WORKERS];
	unsigned int seed = 3;
	pthread_t host;
	int i, round, done, bad = 0;

	p9srv_set_hook(&self->srv, random_faults, &f);
	pthread_create(&host, NULL, host_locker, &h);
	for (i = 0; i < WORKERS; i++)
		w[i] = spawn(random_worker, self->path);
	for (round = 0; round < ROUNDS; round++) {
		bool killed[WORKERS] = {};

		for (i = 0; i < WORKERS; i++)
			go(&w[i]);
		if (kill_some) {
			i = rand_r(&seed) % WORKERS;
			sleep_ms(5 + rand_r(&seed) % 150);
			kill(w[i].pid, SIGKILL);
			killed[i] = true;
		}
		for (i = 0; i < WORKERS; i++) {
			if (killed[i] || !recv_int(&w[i], 60000, &done)) {
				reap(&w[i]);
				w[i] = spawn(random_worker, self->path);
			}
		}
		if (!agree(&self->st, &self->srv, 0)) {
			TH_LOG("round %d: the guest and the server differ",
			       round);
			if (++bad >= 3)
				break;
		}
	}
	EXPECT_EQ(0, bad);
	for (i = 0; i < WORKERS; i++)
		reap(&w[i]);
	__atomic_store_n(&h.stop, true, __ATOMIC_RELAXED);
	pthread_join(host, NULL);
	p9srv_set_hook(&self->srv, NULL, NULL);
	p9srv_set(&self->srv, -1, 0, P9SRV_EOF, P9_LOCK_UNLCK);
	p9srv_set(&self->srv, -2, 0, P9SRV_EOF, P9_LOCK_UNLCK);
	EXPECT_TRUE(agree(&self->st, &self->srv, 0));
	EXPECT_EQ(0, p9srv_ranges(&self->srv, 0, NULL, 0));
}

TEST_F_TIMEOUT(p9lock, random_requests_agree, 300)
{
	random_rounds(_metadata, self, false);
}

TEST_F_TIMEOUT(p9lock, random_requests_with_kills_agree, 300)
{
	random_rounds(_metadata, self, true);
}

TEST_HARNESS_MAIN
