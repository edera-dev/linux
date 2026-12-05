// SPDX-License-Identifier: GPL-2.0-only
/*
 * This file contians vfs file ops for 9P2000.
 *
 *  Copyright (C) 2004 by Eric Van Hensbergen <ericvh@gmail.com>
 *  Copyright (C) 2002 by Ron Minnich <rminnich@lanl.gov>
 */

#include <linux/module.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/filelock.h>
#include <linux/sched.h>
#include <linux/file.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/list.h>
#include <linux/pagemap.h>
#include <linux/utsname.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/slab.h>
#include <net/9p/9p.h>
#include <net/9p/client.h>

#include "v9fs.h"
#include "v9fs_vfs.h"
#include "fid.h"
#include "cache.h"

static const struct vm_operations_struct v9fs_mmap_file_vm_ops;

/**
 * v9fs_file_open - open a file (or directory)
 * @inode: inode to be opened
 * @file: file being opened
 *
 */

int v9fs_file_open(struct inode *inode, struct file *file)
{
	int err;
	struct v9fs_session_info *v9ses;
	struct p9_fid *fid;
	int omode;
	int o_append;

	p9_debug(P9_DEBUG_VFS, "inode: %p file: %p\n", inode, file);
	v9ses = v9fs_inode2v9ses(inode);
	if (v9fs_proto_dotl(v9ses)) {
		omode = v9fs_open_to_dotl_flags(file->f_flags);
		o_append = P9_DOTL_APPEND;
	} else {
		omode = v9fs_uflags2omode(file->f_flags,
					v9fs_proto_dotu(v9ses));
		o_append = P9_OAPPEND;
	}
	fid = file->private_data;
	if (!fid) {
		fid = v9fs_fid_clone(file_dentry(file));
		if (IS_ERR(fid))
			return PTR_ERR(fid);

		if ((v9ses->cache & CACHE_WRITEBACK) && (omode & P9_OWRITE)) {
			int writeback_omode = (omode & ~(P9_OWRITE | o_append)) | P9_ORDWR;

			p9_debug(P9_DEBUG_CACHE, "write-only file with writeback enabled, try opening O_RDWR\n");

			err = p9_client_open(fid, writeback_omode);
			if (err < 0) {
				p9_debug(P9_DEBUG_CACHE, "could not open O_RDWR, disabling caches\n");
				err = p9_client_open(fid, omode);
				fid->mode |= P9L_DIRECT;
			}
		} else {
			err = p9_client_open(fid, omode);
		}
		if (err < 0) {
			p9_fid_put(fid);
			return err;
		}
		if ((file->f_flags & O_APPEND) &&
			(!v9fs_proto_dotu(v9ses) && !v9fs_proto_dotl(v9ses)))
			generic_file_llseek(file, 0, SEEK_END);

		file->private_data = fid;
	}

#ifdef CONFIG_9P_FSCACHE
	if (v9ses->cache & CACHE_FSCACHE)
		fscache_use_cookie(v9fs_inode_cookie(V9FS_I(inode)),
				   file->f_mode & FMODE_WRITE);
#endif
	v9fs_fid_add_modes(fid, v9ses->flags, v9ses->cache, file->f_flags);
	v9fs_open_fid_add(inode, &fid);
	return 0;
}

/**
 * v9fs_file_lock - lock a file (or directory)
 * @filp: file to be locked
 * @cmd: lock command
 * @fl: file lock structure
 *
 * Bugs: this looks like a local only lock, we should extend into 9P
 *       by using open exclusive
 */

static int v9fs_file_lock(struct file *filp, int cmd, struct file_lock *fl)
{
	struct inode *inode = file_inode(filp);

	p9_debug(P9_DEBUG_VFS, "filp: %p lock: %p\n", filp, fl);

	if ((IS_SETLK(cmd) || IS_SETLKW(cmd)) && fl->c.flc_type != F_UNLCK) {
		filemap_write_and_wait(inode->i_mapping);
		invalidate_mapping_pages(&inode->i_data, 0, -1);
	}

	return 0;
}

/* The 9P lock type for a VFS lock type. */
static u8 v9fs_lock_type(unsigned char type)
{
	switch (type) {
	case F_RDLCK:
		return P9_LOCK_TYPE_RDLCK;
	case F_WRLCK:
		return P9_LOCK_TYPE_WRLCK;
	default:
		return P9_LOCK_TYPE_UNLCK;
	}
}

/* The 9P length of @start..@end, where 0 runs to the end of the file. */
static u64 v9fs_lock_length(loff_t start, loff_t end)
{
	return end == OFFSET_MAX ? 0 : end - start + 1;
}

/* A lock request in flight. */
struct v9fs_lock_req {
	struct list_head list;
	fl_owner_t owner;
	loff_t start;
	loff_t end;
};

/* A range that a POSIX lock owner held before a request changed it. */
struct v9fs_held_lock {
	loff_t start;
	loff_t end;
	pid_t pid;
	unsigned char type;
};

/* A request on @fl's range for @fl's owner and file that never waits. */
static void v9fs_init_lock_like(struct file_lock *piece, struct file *filp,
				struct file_lock *fl)
{
	locks_init_lock(piece);
	piece->c.flc_owner = fl->c.flc_owner;
	piece->c.flc_flags = fl->c.flc_flags & ~FL_SLEEP;
	piece->c.flc_pid = fl->c.flc_pid;
	piece->c.flc_file = filp;
	piece->c.flc_type = fl->c.flc_type;
	piece->fl_start = fl->fl_start;
	piece->fl_end = fl->fl_end;
}

/* Take @fl here, but fail with -EAGAIN rather than wait for a conflict. */
static int v9fs_lock_nowait(struct file *filp, struct file_lock *fl)
{
	unsigned int flags = fl->c.flc_flags;
	int res;

	fl->c.flc_flags &= ~FL_SLEEP;
	res = locks_lock_file_wait(filp, fl);
	fl->c.flc_flags = flags;
	return res;
}

/*
 * Set each part of @start..@end for @fl's owner here to @type, but give the
 * @n ranges in @held back their own type and pid, so F_UNLCK puts back what
 * the owner held and unlocks the rest, and F_RDLCK takes the gaps between
 * them. It goes through @filp, which stays open for the request, so what it
 * sets never outlives its file, and fcntl_setlk_recover() removes a POSIX
 * lock that it sets after a racing close. Every part is tried, and the first
 * error is returned.
 */
static int v9fs_set_held_locks(struct file *filp, struct file_lock *fl,
			       loff_t start, loff_t end,
			       const struct v9fs_held_lock *held, int n,
			       unsigned char type)
{
	struct file_lock piece;
	loff_t next = start;
	int i = 0, res = 0, err;

	v9fs_init_lock_like(&piece, filp, fl);
	/* Each step is a held range or the gap before the next one. */
	for (;;) {
		loff_t step_end = i < n ? held[i].start - 1 : end;

		piece.c.flc_type = type;
		piece.c.flc_pid = fl->c.flc_pid;
		if (i < n && held[i].start == next) {
			piece.c.flc_type = held[i].type;
			piece.c.flc_pid = held[i].pid;
			step_end = held[i].end;
			i++;
		}
		piece.fl_start = next;
		piece.fl_end = step_end;
		err = locks_lock_file_wait(filp, &piece);
		if (!res)
			res = err;
		if (step_end == end)
			break;
		/*
		 * A close unlocks what a killed task leaves of a long list,
		 * but an open file description can outlive the task, so an
		 * undo for one always finishes.
		 */
		if (i > 1024 && fatal_signal_pending(current) &&
		    (type != F_UNLCK || fl->c.flc_owner != filp))
			return -ERESTARTSYS;
		next = step_end + 1;
		cond_resched();
	}
	return res;
}

/* Unlock @flock's range on the server for a lock that this kernel lacks. */
static void v9fs_unlock_server(struct p9_fid *fid,
			       const struct p9_flock *flock)
{
	struct p9_flock req = *flock;
	u8 status;

	req.type = P9_LOCK_TYPE_UNLCK;
	req.flags &= ~P9_LOCK_FLAGS_BLOCK;
	p9_client_lock_dotl(fid, &req, &status);
}

/*
 * Start @req unless its owner has one in flight on @v9inode for a range that
 * overlaps, between the local step and the grant or revert. The second would
 * take what the first raised here for a lock that the owner holds, and the
 * revert of one would undo the other.
 */
static bool v9fs_start_lock_req(struct v9fs_inode *v9inode,
				struct v9fs_lock_req *req)
{
	struct v9fs_lock_req *other;
	bool start = true;

	spin_lock(&v9inode->lock_req_lock);
	list_for_each_entry(other, &v9inode->lock_reqs, list) {
		if (other->owner == req->owner &&
		    other->start <= req->end && other->end >= req->start)
			start = false;
	}
	if (start)
		list_add(&req->list, &v9inode->lock_reqs);
	spin_unlock(&v9inode->lock_req_lock);
	return start;
}

static int v9fs_file_do_lock(struct file *filp, int cmd, struct file_lock *fl)
{
	struct p9_flock flock;
	struct p9_fid *fid;
	uint8_t status = P9_LOCK_ERROR;
	int res = 0;
	struct v9fs_session_info *v9ses;
	struct v9fs_inode *v9inode = V9FS_I(file_inode(filp));
	struct v9fs_lock_req req = {
		.owner = fl->c.flc_owner,
		.start = fl->fl_start,
		.end = fl->fl_end,
	};
	unsigned long delay = 0;
	struct v9fs_held_lock *held = NULL;
	int nheld = 0, cap = 0;
	bool lower, conflict, blocked;
	unsigned char old = F_UNLCK;
	/*
	 * Taking the lock widens @fl when it merges with an adjacent one, so
	 * the server request and any undo use the range asked for.
	 */
	loff_t start = fl->fl_start, end = fl->fl_end;

	fid = filp->private_data;
	BUG_ON(fid == NULL);

	if (WARN_ON_ONCE(!(fl->c.flc_flags & (FL_POSIX | FL_FLOCK))))
		return -ENOLCK;

	/* convert posix lock to p9 tlock args */
	memset(&flock, 0, sizeof(flock));
	flock.type = v9fs_lock_type(fl->c.flc_type);
	flock.start = start;
	flock.length = v9fs_lock_length(start, end);
	flock.proc_id = fl->c.flc_pid;
	flock.client_id = fid->clnt->name;
	if (IS_SETLKW(cmd))
		flock.flags = P9_LOCK_FLAGS_BLOCK;
	/*
	 * A flock or OFD lock, including the unlock when its file closes, is
	 * owned by the open file rather than by the process.
	 */
	if (fl->c.flc_flags & FL_FLOCK)
		flock.flags |= P9_LOCK_FLAGS_KIND(P9_LOCK_KIND_FLOCK);
	else if (fl->c.flc_owner == filp && fid->clnt->lock_kinds)
		flock.flags |= P9_LOCK_FLAGS_KIND(P9_LOCK_KIND_OFD);

	v9ses = v9fs_inode2v9ses(file_inode(filp));

again:
	conflict = false;
	blocked = false;
	if (fl->c.flc_type != F_UNLCK) {
		res = wait_event_killable(v9inode->lock_req_wq,
					  v9fs_start_lock_req(v9inode, &req));
		if (res < 0)
			goto out;
	}
	if (fl->c.flc_type == F_UNLCK) {
		res = locks_lock_file_wait(filp, fl);
	} else if (fl->c.flc_flags & FL_POSIX) {
		/*
		 * Raise the owner's locks here before the server answers, and
		 * lower them only after a grant, so a failed request lowers
		 * them back to what it recorded, which cannot conflict, and
		 * the server, which changes nothing when it refuses, agrees.
		 */
		for (;;) {
			struct file_lock_context *ctx;
			struct v9fs_held_lock *h;
			struct file_lock *cur;

			nheld = 0;
			lower = false;
			ctx = locks_inode_context(file_inode(filp));
			if (ctx) {
				/* An owner's locks are in start order. */
				spin_lock(&ctx->flc_lock);
				for_each_file_lock(cur, &ctx->flc_posix) {
					if (cur->c.flc_owner != fl->c.flc_owner ||
					    cur->fl_end < start ||
					    cur->fl_start > end)
						continue;
					if (cur->c.flc_type == F_WRLCK)
						lower = fl->c.flc_type == F_RDLCK;
					if (nheld++ >= cap)
						continue;
					h = &held[nheld - 1];
					h->start = max(cur->fl_start, start);
					h->end = min(cur->fl_end, end);
					h->pid = cur->c.flc_pid;
					h->type = cur->c.flc_type;
				}
				spin_unlock(&ctx->flc_lock);
			}
			if (nheld <= cap)
				break;
			kvfree(held);
			held = kvmalloc_array(nheld, sizeof(*held),
					      GFP_KERNEL_ACCOUNT);
			if (!held) {
				res = -ENOLCK;
				goto done;
			}
			cap = nheld;
		}
		if (lower) {
			/*
			 * A read lock over the owner's write locks keeps them
			 * until the grant lowers them.
			 */
			res = v9fs_set_held_locks(filp, fl, start, end, held,
						  nheld, F_RDLCK);
			if (res < 0)
				v9fs_set_held_locks(filp, fl, start, end, held,
						    nheld, F_UNLCK);
		} else {
			res = v9fs_lock_nowait(filp, fl);
			fl->fl_start = start;
			fl->fl_end = end;
		}
	} else {
		struct file_lock_context *ctx;
		struct file_lock *cur;

		old = F_UNLCK;
		ctx = locks_inode_context(file_inode(filp));
		if (ctx) {
			spin_lock(&ctx->flc_lock);
			for_each_file_lock(cur, &ctx->flc_flock) {
				if (cur->c.flc_file == filp)
					old = cur->c.flc_type;
			}
			spin_unlock(&ctx->flc_lock);
		}
		/*
		 * flock(2) raises the lock here before the server answers, but
		 * a downgrade, which cannot conflict, waits for the grant.
		 */
		lower = old == F_WRLCK && fl->c.flc_type == F_RDLCK;
		if (!lower) {
			res = v9fs_lock_nowait(filp, fl);
			/*
			 * The conversion dropped the old lock here, as flock(2)
			 * does, so drop it on the server too, where it would
			 * block others that this kernel no longer does.
			 */
			if (res == -EAGAIN && old != F_UNLCK)
				v9fs_unlock_server(fid, &flock);
		}
	}
	if (res < 0) {
		conflict = res == -EAGAIN;
		goto done;
	}

	res = p9_client_lock_dotl(fid, &flock, &status);
	if (res == 0) {
		/* map 9p status to VFS status */
		switch (status) {
		case P9_LOCK_SUCCESS:
			break;
		case P9_LOCK_BLOCKED:
			blocked = true;
			res = -EAGAIN;
			break;
		default:
			WARN_ONCE(1, "unknown lock status code: %d\n", status);
			fallthrough;
		case P9_LOCK_ERROR:
		case P9_LOCK_GRACE:
			res = -ENOLCK;
			break;
		}
	}

	if (res == 0 && fl->c.flc_type != F_UNLCK) {
		/*
		 * The grant only lowers what the owner raised above, but it
		 * also puts back a lock that a racing unlock, or close of
		 * another fd, removed, so that a later close unlocks it on the
		 * server too. If another owner took the range in between,
		 * neither side keeps it.
		 */
		res = v9fs_lock_nowait(filp, fl);
		if (res < 0) {
			conflict = res == -EAGAIN;
			v9fs_set_held_locks(filp, fl, start, end, NULL, 0,
					    F_UNLCK);
			v9fs_unlock_server(fid, &flock);
		}
	} else if (res < 0 && fl->c.flc_type != F_UNLCK &&
		   !(res == -ERESTARTSYS && fid->clnt->lock_kinds)) {
		/*
		 * incase server returned error for lock request, revert
		 * it locally. Even if this fails we want to return the remote
		 * error. But a killed task that gave up on this Tlock keeps
		 * the lock here, because the server may still grant it, and
		 * the close then unlocks it on the server after that Tlock.
		 */
		if (fl->c.flc_flags & FL_POSIX) {
			v9fs_set_held_locks(filp, fl, start, end, held, nheld,
					    F_UNLCK);
		} else if (blocked || !lower) {
			/*
			 * A server drops the old flock when it refuses a
			 * conversion, and keeps it after an error.
			 */
			v9fs_set_held_locks(filp, fl, start, end, NULL, 0,
					    blocked ? F_UNLCK : old);
		}
	}

done:
	if (fl->c.flc_type != F_UNLCK) {
		spin_lock(&v9inode->lock_req_lock);
		list_del(&req.list);
		spin_unlock(&v9inode->lock_req_lock);
		wake_up_all(&v9inode->lock_req_wq);
	}
	if (IS_SETLKW(cmd) && conflict) {
		struct file_lock probe;

		/* Wait for the conflict without taking anything. */
		v9fs_init_lock_like(&probe, filp, fl);
		probe.c.flc_flags |= FL_ACCESS | FL_SLEEP;
		res = locks_lock_file_wait(filp, &probe);
		if (res == 0)
			goto again;
	} else if (IS_SETLKW(cmd) && blocked) {
		/*
		 * if its a blocked request and we get P9_LOCK_BLOCKED as the
		 * status for lock request, keep on trying. The revert above
		 * runs before the sleep, so no other owner here waits for a
		 * lock that the server has not granted.
		 */
		res = locks_retry_sleep(&delay, v9ses->session_lock_timeout);
		if (res == 0)
			goto again;
	}
out:
	kvfree(held);
	return res;
}

static int v9fs_file_getlock(struct file *filp, struct file_lock *fl)
{
	struct p9_getlock glock;
	struct p9_fid *fid;
	unsigned char type = fl->c.flc_type;
	int res = 0;

	fid = filp->private_data;
	BUG_ON(fid == NULL);

	/* Overwrites the type with F_UNLCK when nothing here conflicts. */
	posix_test_lock(filp, fl);
	/*
	 * if we have a conflicting lock locally, no need to validate
	 * with server
	 */
	if (fl->c.flc_type != F_UNLCK)
		return res;
	/* F_OFD_GETLK with F_UNLCK asks only about this open file's locks. */
	if (type == F_UNLCK)
		return res;

	/* convert posix lock to p9 tgetlock args */
	memset(&glock, 0, sizeof(glock));
	glock.type  = P9_LOCK_TYPE_UNLCK;
	/*
	 * A server that keeps the kinds of lock apart tests the type asked
	 * for, so a read lock is not reported as conflicting with another.
	 */
	if (fid->clnt->lock_kinds)
		glock.type = v9fs_lock_type(type);
	glock.start = fl->fl_start;
	glock.length = v9fs_lock_length(fl->fl_start, fl->fl_end);
	glock.proc_id = fl->c.flc_pid;
	glock.client_id = fid->clnt->name;

	res = p9_client_getlock_dotl(fid, &glock);
	if (res < 0)
		goto out;
	/* map 9p lock type to os lock type */
	switch (glock.type) {
	case P9_LOCK_TYPE_RDLCK:
		fl->c.flc_type = F_RDLCK;
		break;
	case P9_LOCK_TYPE_WRLCK:
		fl->c.flc_type = F_WRLCK;
		break;
	case P9_LOCK_TYPE_UNLCK:
		fl->c.flc_type = F_UNLCK;
		break;
	}
	if (glock.type != P9_LOCK_TYPE_UNLCK) {
		fl->fl_start = glock.start;
		if (glock.length == 0)
			fl->fl_end = OFFSET_MAX;
		else
			fl->fl_end = glock.start + glock.length - 1;
		fl->c.flc_pid = -glock.proc_id;
	}
out:
	if (glock.client_id != fid->clnt->name)
		kfree(glock.client_id);
	return res;
}

/**
 * v9fs_file_lock_dotl - lock a file (or directory)
 * @filp: file to be locked
 * @cmd: lock command
 * @fl: file lock structure
 *
 */

static int v9fs_file_lock_dotl(struct file *filp, int cmd, struct file_lock *fl)
{
	struct inode *inode = file_inode(filp);
	int ret = -ENOLCK;

	p9_debug(P9_DEBUG_VFS, "filp: %p cmd:%d lock: %p name: %pD\n",
		 filp, cmd, fl, filp);

	if ((IS_SETLK(cmd) || IS_SETLKW(cmd)) && fl->c.flc_type != F_UNLCK) {
		filemap_write_and_wait(inode->i_mapping);
		invalidate_mapping_pages(&inode->i_data, 0, -1);
	}

	if (IS_SETLK(cmd) || IS_SETLKW(cmd))
		ret = v9fs_file_do_lock(filp, cmd, fl);
	else if (IS_GETLK(cmd))
		ret = v9fs_file_getlock(filp, fl);
	else
		ret = -EINVAL;
	return ret;
}

/**
 * v9fs_file_flock_dotl - lock a file
 * @filp: file to be locked
 * @cmd: lock command
 * @fl: file lock structure
 *
 */

static int v9fs_file_flock_dotl(struct file *filp, int cmd,
	struct file_lock *fl)
{
	struct inode *inode = file_inode(filp);
	struct p9_fid *fid = filp->private_data;
	int ret = -ENOLCK;

	p9_debug(P9_DEBUG_VFS, "filp: %p cmd:%d lock: %p name: %pD\n",
		 filp, cmd, fl, filp);

	if (!(fl->c.flc_flags & FL_FLOCK))
		goto out_err;

	if ((IS_SETLK(cmd) || IS_SETLKW(cmd)) && fl->c.flc_type != F_UNLCK) {
		filemap_write_and_wait(inode->i_mapping);
		invalidate_mapping_pages(&inode->i_data, 0, -1);
	}
	/* Convert flock to posix lock, unless the server keeps them apart */
	if (!fid->clnt->lock_kinds) {
		fl->c.flc_flags |= FL_POSIX;
		fl->c.flc_flags ^= FL_FLOCK;
	}

	if (IS_SETLK(cmd) | IS_SETLKW(cmd))
		ret = v9fs_file_do_lock(filp, cmd, fl);
	else
		ret = -EINVAL;
out_err:
	return ret;
}

/**
 * v9fs_file_read_iter - read from a file
 * @iocb: The operation parameters
 * @to: The buffer to read into
 *
 */
static ssize_t
v9fs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct p9_fid *fid = iocb->ki_filp->private_data;

	p9_debug(P9_DEBUG_VFS, "fid %d count %zu offset %lld\n",
		 fid->fid, iov_iter_count(to), iocb->ki_pos);

	if (fid->mode & P9L_DIRECT)
		return netfs_unbuffered_read_iter(iocb, to);

	p9_debug(P9_DEBUG_VFS, "(cached)\n");
	return netfs_file_read_iter(iocb, to);
}

/*
 * v9fs_file_splice_read - splice-read from a file
 * @in: The 9p file to read from
 * @ppos: Where to find/update the file position
 * @pipe: The pipe to splice into
 * @len: The maximum amount of data to splice
 * @flags: SPLICE_F_* flags
 */
static ssize_t v9fs_file_splice_read(struct file *in, loff_t *ppos,
				     struct pipe_inode_info *pipe,
				     size_t len, unsigned int flags)
{
	struct p9_fid *fid = in->private_data;

	p9_debug(P9_DEBUG_VFS, "fid %d count %zu offset %lld\n",
		 fid->fid, len, *ppos);

	if (fid->mode & P9L_DIRECT)
		return copy_splice_read(in, ppos, pipe, len, flags);
	return filemap_splice_read(in, ppos, pipe, len, flags);
}

/**
 * v9fs_file_write_iter - write to a file
 * @iocb: The operation parameters
 * @from: The data to write
 *
 */
static ssize_t
v9fs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct p9_fid *fid = file->private_data;

	p9_debug(P9_DEBUG_VFS, "fid %d\n", fid->fid);

	if (fid->mode & (P9L_DIRECT | P9L_NOWRITECACHE))
		return netfs_unbuffered_write_iter(iocb, from);

	p9_debug(P9_DEBUG_CACHE, "(cached)\n");
	return netfs_file_write_iter(iocb, from);
}

static int v9fs_file_fsync(struct file *filp, loff_t start, loff_t end,
			   int datasync)
{
	struct p9_fid *fid;
	struct inode *inode = filp->f_mapping->host;
	struct p9_wstat wstat;
	int retval;

	retval = file_write_and_wait_range(filp, start, end);
	if (retval)
		return retval;

	inode_lock(inode);
	p9_debug(P9_DEBUG_VFS, "filp %p datasync %x\n", filp, datasync);

	fid = filp->private_data;
	v9fs_blank_wstat(&wstat);

	retval = p9_client_wstat(fid, &wstat);
	inode_unlock(inode);

	return retval;
}

int v9fs_file_fsync_dotl(struct file *filp, loff_t start, loff_t end,
			 int datasync)
{
	struct p9_fid *fid;
	struct inode *inode = filp->f_mapping->host;
	int retval;

	retval = file_write_and_wait_range(filp, start, end);
	if (retval)
		return retval;

	inode_lock(inode);
	p9_debug(P9_DEBUG_VFS, "filp %p datasync %x\n", filp, datasync);

	fid = filp->private_data;

	retval = p9_client_fsync(fid, datasync);
	inode_unlock(inode);

	return retval;
}

static int
v9fs_file_mmap_prepare(struct vm_area_desc *desc)
{
	int retval;
	struct file *filp = desc->file;
	struct inode *inode = file_inode(filp);
	struct v9fs_session_info *v9ses = v9fs_inode2v9ses(inode);

	p9_debug(P9_DEBUG_MMAP, "filp :%p\n", filp);

	if (!(v9ses->cache & CACHE_WRITEBACK)) {
		p9_debug(P9_DEBUG_CACHE, "(read-only mmap mode)");
		return generic_file_readonly_mmap_prepare(desc);
	}

	retval = generic_file_mmap_prepare(desc);
	if (!retval)
		desc->vm_ops = &v9fs_mmap_file_vm_ops;

	return retval;
}

static vm_fault_t
v9fs_vm_page_mkwrite(struct vm_fault *vmf)
{
	return netfs_page_mkwrite(vmf, NULL);
}

static void v9fs_mmap_vm_close(struct vm_area_struct *vma)
{
	struct inode *inode;

	struct writeback_control wbc = {
		.nr_to_write = LONG_MAX,
		.sync_mode = WB_SYNC_ALL,
		.range_start = (loff_t)vma->vm_pgoff * PAGE_SIZE,
		 /* absolute end, byte at end included */
		.range_end = (loff_t)vma->vm_pgoff * PAGE_SIZE +
			(vma->vm_end - vma->vm_start - 1),
	};

	if (!(vma->vm_flags & VM_SHARED))
		return;

	p9_debug(P9_DEBUG_VFS, "9p VMA close, %p, flushing", vma);

	inode = file_inode(vma->vm_file);
	filemap_fdatawrite_wbc(inode->i_mapping, &wbc);
}

static const struct vm_operations_struct v9fs_mmap_file_vm_ops = {
	.close = v9fs_mmap_vm_close,
	.fault = filemap_fault,
	.map_pages = filemap_map_pages,
	.page_mkwrite = v9fs_vm_page_mkwrite,
};

const struct file_operations v9fs_file_operations = {
	.llseek = generic_file_llseek,
	.read_iter = v9fs_file_read_iter,
	.write_iter = v9fs_file_write_iter,
	.open = v9fs_file_open,
	.release = v9fs_dir_release,
	.lock = v9fs_file_lock,
	.mmap_prepare = generic_file_readonly_mmap_prepare,
	.splice_read = v9fs_file_splice_read,
	.splice_write = iter_file_splice_write,
	.fsync = v9fs_file_fsync,
	.setlease = simple_nosetlease,
};

const struct file_operations v9fs_file_operations_dotl = {
	.llseek = generic_file_llseek,
	.read_iter = v9fs_file_read_iter,
	.write_iter = v9fs_file_write_iter,
	.open = v9fs_file_open,
	.release = v9fs_dir_release,
	.lock = v9fs_file_lock_dotl,
	.flock = v9fs_file_flock_dotl,
	.mmap_prepare = v9fs_file_mmap_prepare,
	.splice_read = v9fs_file_splice_read,
	.splice_write = iter_file_splice_write,
	.fsync = v9fs_file_fsync_dotl,
	.setlease = simple_nosetlease,
};
