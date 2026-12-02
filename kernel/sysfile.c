//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// PA5: Serialize rename operations.
static struct sleeplock rename_lock;

// Initialize the global rename lock.
void
renameinit(void)
{
  initsleeplock(&rename_lock, "rename");
}

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0; // PA5: Store append status

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// PA5: Determine whether ancestor is an ancestor of dir.
// The caller must hold rename_lock and have an active
// filesystem log operation, but must hold no inode locks.
// Returns:
//  1: ancestor contains dir (or is dir itself)
//  0: ancestor does not contain dir
// -1: invalid or unlinked directory
static int
rename_ancestor(struct inode *ancestor, struct inode *dir)
{
  struct inode *cur;
  struct inode *parent;

  cur = idup(dir);

  for (;;) {
    ilock(cur);

    // Only walk through valid, linked directories.
    if (cur->type != T_DIR || cur->nlink == 0) {
      iunlockput(cur);
      return -1;
    }

    // We found the requested ancestor.
    if (cur == ancestor) {
      iunlockput(cur);
      return 1;
    }

    // Reached the root without finding the ancestor.
    if (cur->inum == ROOTINO) {
      iunlockput(cur);
      return 0;
    }

    // Follow the ".." directory entry upward.
    parent = dirlookup(cur, "..", 0);

    // Release the current directory before continuing.
    iunlockput(cur);

    if (parent == 0)
      return -1;

    cur = parent;
  }
}


// PA5: Atomic rename system call.
// Task 2: Atomic rename.
// PA5 Task 2: Atomic rename.
// Stage 2: Same-directory and cross-directory file rename.
// Stage 3: File and directory movement with cycle prevention
uint64
sys_rename(void)
{
  char oldpath[MAXPATH], newpath[MAXPATH];
  char oname[DIRSIZ], nname[DIRSIZ];

  struct inode *dp = 0;
  struct inode *ndp = 0;
  struct inode *ip = 0;
  struct inode *tp = 0;

  // References used to revalidate the directory entries.
  struct inode *ip2 = 0;
  struct inode *tp2 = 0;

  // Parents in their required lock order.
  struct inode *first = 0;
  struct inode *second = 0;

  struct dirent de;
  struct dirent dotdot;
  uint ooff, noff;

  int source_locked = 0;
  int target_locked = 0;
  int isdir = 0;
  int ancestor;
  int r = -1;

  // 1. Retrieve both paths from user space.
  if (argstr(0, oldpath, MAXPATH) < 0 ||
      argstr(1, newpath, MAXPATH) < 0)
    return -1;

  // 2. Serialize renames and begin one log operation.
  acquiresleep(&rename_lock);
  begin_op();

  // 3. Locate both parent directories.
  dp = nameiparent(oldpath, oname);
  ndp = nameiparent(newpath, nname);

  if (dp == 0 || ndp == 0)
    goto done;

  if (dp->dev != ndp->dev)
    goto done;

  // Reject special directory entries.
  if (namecmp(oname, ".") == 0 ||
      namecmp(oname, "..") == 0 ||
      namecmp(nname, ".") == 0 ||
      namecmp(nname, "..") == 0)
    goto done;

  // 4. Preliminary source lookup.
  ilock(dp);

  if (dp->nlink == 0) {
    iunlock(dp);
    goto done;
  }

  ip = dirlookup(dp, oname, 0);
  iunlock(dp);

  if (ip == 0)
    goto done;

  // 5. Preliminary target lookup.
  ilock(ndp);

  if (ndp->nlink == 0) {
    iunlock(ndp);
    goto done;
  }

  tp = dirlookup(ndp, nname, 0);
  iunlock(ndp);

  // 6. Validate types without holding parent locks.
  if (ip != tp) {

    ilock(ip);
    isdir = (ip->type == T_DIR);
    iunlock(ip);

    if (tp != 0) {
      ilock(tp);

      // Reject incompatible file and directory types.
      if ((tp->type == T_DIR) != isdir) {
        iunlock(tp);
        goto done;
      }

      iunlock(tp);
    }

    if (isdir) {

      // Prevent moving a directory into its own subtree.
      ancestor = rename_ancestor(ip, ndp);

      if (ancestor != 0)
        goto done;

      // Prevent replacing an ancestor of the source.
      // This check must happen before acquiring parent locks.
      if (tp != 0) {
        ancestor = rename_ancestor(tp, dp);

        if (ancestor != 0)
          goto done;
      }
    }
  }

  // 7. Determine parent lock ordering.
  first = dp;

  if (dp != ndp) {
    ancestor = rename_ancestor(ndp, dp);

    if (ancestor < 0)
      goto done;

    if (ancestor == 1) {
      // Destination parent is above source parent.
      first = ndp;
      second = dp;
    } else {
      first = dp;
      second = ndp;
    }
  }

  // 8. Acquire parent locks.
  ilock(first);

  if (second != 0)
    ilock(second);

  // Ensure neither parent has been unlinked.
  if (dp->nlink == 0 || ndp->nlink == 0)
    goto unlock;

  // 9. Revalidate both directory entries.
  ip2 = dirlookup(dp, oname, &ooff);
  tp2 = dirlookup(ndp, nname, &noff);

  if (ip2 != ip || tp2 != tp)
    goto unlock;

  // Same inode: successful no-op.
  if (ip == tp) {
    r = 0;
    goto unlock;
  }

  // PA5: Lock the source directory before modifying "..".
  if (isdir) {
    ilock(ip);
    source_locked = 1;

    if (dp != ndp) {

      // Validate the parent link counts before modifying them.
      // The old parent must have a subdirectory to lose.
      // The new parent only gains a link if no target exists.
      if (dp->nlink < 2 ||
          (tp == 0 && ndp->nlink == 0x7fff))
        goto unlock;

      // The second directory entry is "..".
      if (readi(ip, 0, (uint64)&dotdot,
              sizeof(dotdot), sizeof(dotdot))
          != sizeof(dotdot))
        goto unlock;

      // Verify the existing parent reference.
      if (namecmp(dotdot.name, "..") != 0 ||
          dotdot.inum != dp->inum)
        goto unlock;
    }
  }

  // Lock the target inode if it exists.
  // Lock and validate the target inode, if it exists.
  if (tp != 0) {
    ilock(tp);
    target_locked = 1;

    // Validate the target's link count and type.
    if (tp->nlink < 1 ||
        (tp->type == T_DIR) != isdir)
      goto unlock;

    // A directory can only replace an empty directory.
    if (isdir) {
      if (!isdirempty(tp))
        goto unlock;

      // An empty linked directory has nlink == 1 in xv6.
      if (tp->nlink != 1 || ndp->nlink < 2)
        goto unlock;
    }
  }

  // All validation is complete.
  memset(&de, 0, sizeof(de));
  de.inum = ip->inum;
  strncpy(de.name, nname, DIRSIZ);

  // 10. Create or replace the destination.
  if (tp == 0 && dp == ndp) {

    // Same directory: rename the existing entry.
    if (writei(dp, 0, (uint64)&de,
               ooff, sizeof(de)) != sizeof(de))
      panic("rename: source write");

  } else {

    if (tp == 0) {
      // Cross-directory rename: add destination first.
      if (dirlink(ndp, nname, ip->inum) < 0)
        goto unlock;

    } else {
      // Replace the existing destination entry.
      if (writei(ndp, 0, (uint64)&de,
                 noff, sizeof(de)) != sizeof(de))
        panic("rename: target write");

      tp->nlink--;
      iupdate(tp);
    }

    // Remove the original directory entry.
    memset(&de, 0, sizeof(de));

    if (writei(dp, 0, (uint64)&de,
               ooff, sizeof(de)) != sizeof(de))
      panic("rename: source clear");
  }

  // PA5: Update directory parent references and link counts.
  if (isdir) {

    if (dp != ndp) {

      // Update ".." to reference the new parent.
      dotdot.inum = ndp->inum;

      if (writei(ip, 0, (uint64)&dotdot,
                 sizeof(dotdot), sizeof(dotdot))
          != sizeof(dotdot))
        panic("rename: dotdot write");

      // The original parent loses a subdirectory.
      dp->nlink--;
      iupdate(dp);

      // The destination parent gains a link only
      // when no existing directory was replaced.
      if (tp == 0) {
        ndp->nlink++;
        iupdate(ndp);
      }

    } else if (tp != 0) {

      // Same-parent replacement removes one subdirectory.
      dp->nlink--;
      iupdate(dp);
    }
  }

  // Source inode link count remains unchanged.
  r = 0;

unlock:
  // 11. Release locks in reverse order.
  if (target_locked)
    iunlock(tp);

  if (source_locked)
    iunlock(ip);

  if (second != 0)
    iunlock(second);

  iunlock(first);

done:
  // 12. Release all references after unlocking.
  if (tp2 != 0)
    iput(tp2);

  if (ip2 != 0)
    iput(ip2);

  if (tp != 0)
    iput(tp);

  if (ip != 0)
    iput(ip);

  if (ndp != 0)
    iput(ndp);

  if (dp != 0)
    iput(dp);

  // 13. Finish the log operation and release rename lock.
  end_op();
  releasesleep(&rename_lock);

  return r;
}

