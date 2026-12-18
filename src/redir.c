/*-
 * Copyright (c) 1991, 1993
 *	The Regents of the University of California.  All rights reserved.
 * Copyright (c) 1997-2005
 *	Herbert Xu <herbert@gondor.apana.org.au>.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * Kenneth Almquist.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/param.h>	/* PIPE_BUF */
#include <signal.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>

/*
 * Code for dealing with input/output redirection.
 */

#include "main.h"
#include "shell.h"
#include "nodes.h"
#include "jobs.h"
#include "options.h"
#include "expand.h"
#include "redir.h"
#include "output.h"
#include "memalloc.h"
#include "error.h"
#if TARGET_OS_IPHONE
#include <dlfcn.h>
#include <pthread.h>
#include <sys/event.h>
#include "ios_error.h"
#endif


#define EMPTY -2		/* marks an unused slot in redirtab */
#if TARGET_OS_IPHONE
#define INHERITED -3		/* no shell binding */
#endif
#define CLOSED -1		/* fd opened for redir needs to be closed */

#ifndef PIPE_BUF
# define PIPESIZE 4096		/* amount of buffering in a pipe */
#else
# define PIPESIZE PIPE_BUF
#endif


MKINIT
struct redirtab {
	struct redirtab *next;
	int renamed[10];
};


MKINIT __thread struct redirtab *redirlist;

#if TARGET_OS_IPHONE
/* Slot 0 overrides inherited input after an exec without a command.
 * Slots 3 through 9 hold only descriptors owned by this shell.
 */
static __thread int shell_fds[10] = { [0 ... 9] = INHERITED };
#define REDIR_CLOEXEC O_CLOEXEC
#else
/* Bit map of currently closed file descriptors. */
static unsigned closed_redirs;
#define REDIR_CLOEXEC 0
#endif

STATIC int openredirect(union node *);
STATIC int openhere(union node *);

#if !TARGET_OS_IPHONE
#ifdef notyet
STATIC void dupredirect(union node *, int, char[10]);
#else
STATIC void dupredirect(union node *, int);
#endif

static unsigned update_closed_redirs(int fd, int nfd)
{
	unsigned val = closed_redirs;
	unsigned bit = 1 << fd;

	if (nfd >= 0)
		closed_redirs &= ~bit;
	else
		closed_redirs |= bit;

	return val & bit;
}
#else
static void
replace_shell_fd(struct redirtab *save, int fd, int replacement)
{
	int previous = shell_fds[fd];

	if (save && save->renamed[fd] == EMPTY)
		save->renamed[fd] = previous;
	else if (previous >= 0)
		close(previous);
	shell_fds[fd] = replacement;
}

static int
copy_redir_fd(int source, int fd)
{
	int copy = fcntl(fd, F_DUPFD_CLOEXEC, 10);

	if (copy < 0)
		sh_error("%d: %s", source, strerror(errno));
	return copy;
}

static int
prepare_child_fd(int fd, int actual)
{
	int mode = fcntl(actual, F_GETFL);
	int error;

	if (mode < 0) {
		error = errno;
	} else if ((mode & O_ACCMODE) == (fd == 0 ? O_WRONLY : O_RDONLY)) {
		/* ios_dup2 wraps the descriptor in an input or output FILE. */
		error = EBADF;
	} else {
		/* ios_dup2 interprets low sources as logical standard streams. */
		if (actual < 3) {
			int copy = fcntl(actual, F_DUPFD_CLOEXEC, 10);

			error = errno;
			close(actual);
			if (copy < 0)
				sh_error("%d: %s", fd, strerror(error));
			actual = copy;
		}
		return actual;
	}
	close(actual);
	sh_error("%d: %s", fd, strerror(error));
	__builtin_unreachable();
}

/* The caller has already retired any pending stdin it is replacing. */
void
stage_child_input(void (*exchange)(FILE **), FILE *input)
{
	FILE *child[3] = {NULL, NULL, NULL};

	exchange(child);
	child[0] = input;
	exchange(child);
}

struct pending_redirs {
	volatile int fd[3];
};

/* Replacing a pending slot transfers its pipe end away from ios_system.
 * Close it only if no remaining slot or active stream still refers to it. */
static void
discard_replaced_streams(void (*exchange)(FILE **), const struct pending_redirs *pending)
{
	FILE *child[3] = {NULL, NULL, NULL};

	int cancelstate;

	/* Pending streams have no owner in ios_system while detached. */
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
	exchange(child);
	for (int fd = 0; fd < 3; fd++) {
		FILE *old = child[fd];

		if (pending->fd[fd] == INHERITED || !old)
			continue;
		child[fd] = NULL;
		if (old != child[0] && old != child[1] && old != child[2] &&
		    old != thread_stdin && old != thread_stdout && old != thread_stderr)
			fclose(old);
	}
	exchange(child);
	pthread_setcancelstate(cancelstate, NULL);
}

static void
close_pending_redirs(void *argument)
{
	struct pending_redirs *pending = argument;

	for (int fd = 0; fd < 3; fd++)
		if (pending->fd[fd] >= 0)
			close(pending->fd[fd]);
}
#endif


/*
 * Process a list of redirection commands.  If the REDIR_PUSH flag is set,
 * old file descriptors are stashed away so that the redirection can be
 * undone by calling popredir.  If the REDIR_BACKQ flag is set, then the
 * standard output, and the standard error if it becomes a duplicate of
 * stdout, is saved in memory.
 */

void
redirect(union node *redir, int flags)
{
#if TARGET_OS_IPHONE
	struct redirtab *save = flags & REDIR_PUSH ? redirlist : NULL;
	struct pending_redirs pending = { .fd = { INHERITED, INHERITED, INHERITED } };
	struct jmploc frame;
	struct jmploc *saved_handler = handler;
	int streams[3];
	void (*exchange)(FILE **);
	int exec_input = (flags & REDIR_PIPE_EXEC) && shell_fds[0] != INHERITED;
	int raised;

	exchange = redir || exec_input ? dlsym(RTLD_DEFAULT, "ios_exchangeChildStreams") : NULL;
	exec_input = exec_input && exchange;
	if (!redir && !exec_input)
		return;
	streams[0] = (flags & REDIR_USE_EXEC_STDIN) && shell_fds[0] != INHERITED ?
		shell_fds[0] : fileno(thread_stdin);
	streams[1] = fileno(thread_stdout);
	streams[2] = fileno(thread_stderr);
	INTOFF;
	/* Pipe endpoints are staged before evaluating a consumer's redirects.
	 * They are the initial sources, even before ios_system starts the child. */
	if (exchange) {
		FILE *child[3] = {NULL, NULL, NULL};

		exchange(child);
		for (int fd = 0; fd < 3; fd++)
			if (child[fd])
				streams[fd] = fileno(child[fd]);
		exchange(child);
	}
	if (exec_input)
		streams[0] = shell_fds[0];
	/* An expanded heredoc can dispatch commands while opening its input.
	 * Keep earlier redirects out of ios_system's next-command streams. */
	pthread_cleanup_push(close_pending_redirs, &pending);
	raised = setjmp(frame.loc);
	if (raised)
		goto done;
	handler = &frame;
	for (union node *n = redir; n; n = n->nfile.next) {
		int fd = n->nfile.fd;
		int owned = fd >= 3 || (fd == 0 && (flags & REDIR_EXEC_STDIN));
		int source = openredirect(n);
		int newfd = source;

		if (n->type == NTOFD || n->type == NFROMFD) {
			/* openredirect uses -2 to mark a self-duplication. */
			if (source == -2)
				source = fd;
			if (source >= 0) {
				int actual = source < 3 ? streams[source] : shell_fds[source];

				/* A kqueue stands in for a closed standard stream in
				 * ios_system. A no-op kevent identifies it without
				 * changing the descriptor or registering any events. */
				if (actual < 0 ||
				    (source < 3 && kevent(actual, NULL, 0, NULL, 0, NULL) == 0))
					sh_error("%d: %s", source, strerror(EBADF));
				if (source == fd)
					continue;
				newfd = copy_redir_fd(source, actual);
			}
		}

		if (owned) {
			replace_shell_fd(save, fd, newfd);
		} else {
			if (newfd >= 0)
				newfd = prepare_child_fd(fd, newfd);
			if (pending.fd[fd] >= 0)
				close(pending.fd[fd]);
			pending.fd[fd] = newfd;
		}
		if (fd < 3)
			streams[fd] = newfd;
	}
	/* A command redirect can replace the stage's stdin binding. */
	exec_input = exec_input && (pending.fd[0] == INHERITED ||
		(pending.fd[0] == CLOSED && shell_fds[0] == CLOSED));
	/* ios_system needs a valid FILE for each standard stream. A Darwin
	 * kqueue descriptor rejects ordinary reads and writes, so a close
	 * travels through the usual stream handoff without closing the
	 * caller's descriptor. Materialize only the final close for a slot. */
	for (int fd = exec_input ? 1 : 0; fd < 3; fd++) {
		if (pending.fd[fd] == CLOSED) {
			int closed = kqueue();

			if (closed < 0)
				sh_error("%d: %s", fd, strerror(errno));
			pending.fd[fd] = prepare_child_fd(fd, closed);
		}
	}
	if (exchange) {
		/* Mark stdin for retirement. Its replacement FILE is staged below. */
		if (exec_input)
			pending.fd[0] = CLOSED;
		discard_replaced_streams(exchange, &pending);
	}
	for (int fd = exec_input ? 1 : 0; fd < 3; fd++) {
		if (pending.fd[fd] == INHERITED)
			continue;
		if (ios_dup2(pending.fd[fd], fd) < 0)
			sh_error("%d: %s", fd, strerror(errno));
		pending.fd[fd] = CLOSED;
	}
	if (exec_input)
		stage_child_input(exchange, open_exec_stdin());
done:
	handler = saved_handler;
	pthread_cleanup_pop(1);
	if (raised)
		longjmp(saved_handler->loc, raised);
	INTON;
#else
	union node *n;
	struct redirtab *sv;
	int i;
	int fd;
	int newfd;
	int *p;
#if notyet
	char memory[10];	/* file descriptors to write to memory */

	for (i = 10 ; --i >= 0 ; )
		memory[i] = 0;
	memory[1] = flags & REDIR_BACKQ;
#endif
	if (!redir)
		return;
	sv = NULL;
	INTOFF;
	if (likely(flags & REDIR_PUSH))
		sv = redirlist;
	n = redir;
	do {
		newfd = openredirect(n);
		if (newfd < -1)
			continue;

		fd = n->nfile.fd;

		if (sv) {
			int closed;

			p = &sv->renamed[fd];
			i = *p;

			closed = update_closed_redirs(fd, newfd);

			if (likely(i == EMPTY)) {
				i = CLOSED;
				if (fd != newfd && !closed) {
					i = savefd(fd, fd);
					fd = -1;
				}
			}

			*p = i;
		}

		if (fd == newfd)
			continue;

#ifdef notyet
		dupredirect(n, newfd, memory);
#else
		dupredirect(n, newfd);
#endif
	} while ((n = n->nfile.next));
	INTON;
#ifdef notyet
	if (memory[1])
		out1 = &memout;
	if (memory[2])
		out2 = &memout;
#endif
	if (flags & REDIR_SAVEFD2 && sv->renamed[2] >= 0)
		preverrout.fd = sv->renamed[2];
#endif
}


STATIC int
openredirect(union node *redir)
{
	struct stat64 sb;
	char *fname;
	int f;

	switch (redir->nfile.type) {
	case NFROM:
		fname = redir->nfile.expfname;
		if ((f = open64(fname, O_RDONLY|REDIR_CLOEXEC)) < 0)
			goto eopen;
		break;
	case NFROMTO:
		fname = redir->nfile.expfname;
		if ((f = open64(fname, O_RDWR|O_CREAT|REDIR_CLOEXEC, 0666)) < 0)
			goto ecreate;
		break;
	case NTO:
		/* Take care of noclobber mode. */
		if (Cflag) {
			fname = redir->nfile.expfname;
			if (stat64(fname, &sb) < 0) {
				if ((f = open64(fname, O_WRONLY|O_CREAT|O_EXCL|REDIR_CLOEXEC, 0666)) < 0)
					goto ecreate;
			} else if (!S_ISREG(sb.st_mode)) {
				if ((f = open64(fname, O_WRONLY|REDIR_CLOEXEC, 0666)) < 0)
					goto ecreate;
				if (!fstat64(f, &sb) && S_ISREG(sb.st_mode)) {
					close(f);
					errno = EEXIST;
					goto ecreate;
				}
			} else {
				errno = EEXIST;
				goto ecreate;
			}
			break;
		}
		/* FALLTHROUGH */
	case NCLOBBER:
		fname = redir->nfile.expfname;
		if ((f = open64(fname, O_WRONLY|O_CREAT|O_TRUNC|REDIR_CLOEXEC, 0666)) < 0)
			goto ecreate;
		break;
	case NAPPEND:
		fname = redir->nfile.expfname;
		if ((f = open64(fname, O_WRONLY|O_CREAT|O_APPEND|REDIR_CLOEXEC, 0666)) < 0)
			goto ecreate;
		break;
	case NTOFD:
	case NFROMFD:
		f = redir->ndup.dupfd;
		if (f == redir->nfile.fd)
			f = -2;
		break;
	default:
#ifdef DEBUG
		abort();
#endif
		/* Fall through to eliminate warning. */
	case NHERE:
	case NXHERE:
		f = openhere(redir);
		break;
	}

	return f;
ecreate:
	sh_error("cannot create %s: %s", fname, errmsg(errno, E_CREAT));
eopen:
	sh_error("cannot open %s: %s", fname, errmsg(errno, E_OPEN));
}


#if !TARGET_OS_IPHONE
STATIC void
#ifdef notyet
dupredirect(redir, f, memory)
#else
dupredirect(redir, f)
#endif
	union node *redir;
	int f;
#ifdef notyet
	char memory[10];
#endif
	{
	int fd = redir->nfile.fd;
	int err = 0;

#ifdef notyet
	memory[fd] = 0;
#endif
	if (redir->nfile.type == NTOFD || redir->nfile.type == NFROMFD) {
		/* if not ">&-" */
		if (f >= 0) {
#ifdef notyet
			if (memory[f])
				memory[fd] = 1;
			else
#endif
				if (dup2(f, fd) < 0) {
					err = errno;
					goto err;
				}
			return;
		}
		f = fd;
	} else if (dup2(f, fd) < 0)
		err = errno;

	close(f);
	if (err < 0)
		goto err;

	return;

err:
	sh_error("%d: %s", f, strerror(err));
}

#endif

/*
 * Handle here documents.  Normally we fork off a process to write the
 * data to a pipe.  If the document is short, we can stuff the data in
 * the pipe without forking.
 */

STATIC int
openhere(union node *redir)
{
	char *p;
	int pip[2];
	size_t len = 0;

	p = redir->nhere.doc->narg.text;
	if (redir->type == NXHERE) {
		expandarg(redir->nhere.doc, NULL, EXP_QUOTED);
		p = stackblock();
	}

	len = strlen(p);
#if TARGET_OS_IPHONE
	/* ios_system fork reserves a PID without starting a pipe writer. */
	if (len > PIPESIZE) {
		FILE *file = tmpfile();
		struct pending_redirs pending = { .fd = { -1, -1, -1 } };
		int fd, error, cancelstate;

		if (!file)
			sh_error("cannot create here document: %s", strerror(errno));
		/* Hand off the anonymous file to the private descriptor before
		 * allowing cancellation during the potentially long write. */
		pthread_cleanup_push(close_pending_redirs, &pending);
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
		pending.fd[0] = fd = fcntl(fileno(file), F_DUPFD_CLOEXEC, 10);
		error = fd < 0 ? errno : 0;
		fclose(file);
		pthread_setcancelstate(cancelstate, NULL);
		if (fd >= 0 && (xwrite(fd, p, len) || lseek(fd, 0, SEEK_SET) < 0))
			error = errno ? errno : EIO;
		pthread_cleanup_pop(error != 0);
		if (error)
			sh_error("cannot prepare here document: %s", strerror(error));
		return fd;
	}
#endif

	if (pipe(pip) < 0)
		sh_error("Pipe call failed");
#if TARGET_OS_IPHONE
	if (fcntl(pip[0], F_SETFD, FD_CLOEXEC) < 0) {
		int error = errno;

		close(pip[0]);
		close(pip[1]);
		sh_error("cannot keep here document input private: %s", strerror(error));
	}
#endif

	if (len <= PIPESIZE) {
#if TARGET_OS_IPHONE
		struct pending_redirs pending = { .fd = { pip[0], pip[1], -1 } };
		int cancelstate;
		pthread_cleanup_push(close_pending_redirs, &pending);
		xwrite(pip[1], p, len);
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
		close(pip[1]);
		pending.fd[1] = -1;
		pthread_setcancelstate(cancelstate, NULL);
		pthread_cleanup_pop(0);
		return pip[0];
#else
		xwrite(pip[1], p, len);
		goto out;
#endif
	}

	if (forkshell((struct job *)NULL, (union node *)NULL, FORK_NOJOB) == 0) {
		close(pip[0]);
		signal(SIGINT, SIG_IGN);
		signal(SIGQUIT, SIG_IGN);
		signal(SIGHUP, SIG_IGN);
#ifdef SIGTSTP
		signal(SIGTSTP, SIG_IGN);
#endif
		signal(SIGPIPE, SIG_DFL);
		xwrite(pip[1], p, len);
		_exit(0);
	}
#if !TARGET_OS_IPHONE
out:
#endif
	close(pip[1]);
	return pip[0];
}



/*
 * Undo the effects of the last redirection.
 */

void
popredir(int drop)
{
	struct redirtab *rp;
	int i;

	INTOFF;
	rp = redirlist;
	for (i = 0 ; i < 10 ; i++) {
#if TARGET_OS_IPHONE
		int saved = rp->renamed[i];

		if (saved == EMPTY)
			continue;
		if (drop) {
			if (saved >= 0)
				close(saved);
		} else {
			if (shell_fds[i] >= 0)
				close(shell_fds[i]);
			shell_fds[i] = saved;
		}
#else
		int closed;

		if (rp->renamed[i] == EMPTY)
			continue;

		closed = drop ? 1 : update_closed_redirs(i, rp->renamed[i]);

		switch (rp->renamed[i]) {
		case CLOSED:
			if (!closed)
				close(i);
			break;
		default:
			if (!drop)
				dup2(rp->renamed[i], i);
			close(rp->renamed[i]);
			break;
		}
#endif
	}
	redirlist = rp->next;
	ckfree(rp);
	INTON;
}

#if TARGET_OS_IPHONE
void
use_redirected_stdin(void)
{
	/* The group stream is now inherited input. An exec inside the group
	 * can replace it until the group's frame restores the caller binding. */
	replace_shell_fd(redirlist, 0, INHERITED);
}

static int
read_closed_stdin(void *cookie, char *buf, int size)
{
	(void)cookie;
	(void)buf;
	(void)size;
	errno = EBADF;
	return -1;
}

FILE *
open_exec_stdin(void)
{
	int fd = shell_fds[0];
	FILE *stream;

	if (fd == INHERITED)
		return NULL;
	if (fd == CLOSED) {
		stream = funopen(NULL, read_closed_stdin, NULL, NULL, NULL);
	} else {
		int mode = fcntl(fd, F_GETFL);
		int copy;

		if (mode < 0)
			sh_error("0: %s", strerror(errno));
		copy = copy_redir_fd(0, fd);
		stream = fdopen(copy, (mode & O_ACCMODE) == O_WRONLY ? "w" : "r");
		if (!stream) {
			int error = errno;

			close(copy);
			errno = error;
		}
	}
	if (!stream)
		sh_error("0: %s", strerror(errno));
	/* Each command closes its own wrapper. A nonseekable input cannot
	 * return bytes that stdio read ahead but the command never consumed. */
	if (fd >= 0 && lseek(fd, 0, SEEK_CUR) < 0 &&
	    setvbuf(stream, NULL, _IONBF, 0) != 0) {
		fclose(stream);
		sh_error("0: cannot disable buffering on exec input");
	}
	return stream;
}

void
close_shell_redirs(void *unused)
{
	struct redirtab *frame;
	int i;

	(void)unused;
	while ((frame = redirlist)) {
		for (i = 0; i < 10; i++)
			if (frame->renamed[i] >= 0)
				close(frame->renamed[i]);
		redirlist = frame->next;
		ckfree(frame);
	}
	for (i = 0; i < 10; i++) {
		if (shell_fds[i] >= 0)
			close(shell_fds[i]);
		shell_fds[i] = INHERITED;
	}
}
#endif

/*
 * Undo all redirections.  Called on error or interrupt.
 */

#ifdef mkinit

INCLUDE "redir.h"

EXITRESET {
	/*
	 * Discard all saved file descriptors.
	 */
	unwindredir(0);
}

FORKRESET {
	redirlist = NULL;
}

#endif

#if TARGET_OS_IPHONE
// Include file for getrlimit/setrlimit:
#include <sys/resource.h>
#endif

/*
 * Move a file descriptor to > 10.  Invokes sh_error on error unless
 * the original file dscriptor is not open.
 */
// iOS: savefd (and specifically the call to fcntl(from, F_DUPFD, 10); is the reason for the crash on iOS.
// iOS 16.3: fcntl(from, F_DUPFD, 10) works now???
// iOS 26.3: fcntl(from, F_DUPFD, 10) is crashing again.
// savefd is crashing because from (here, 3) is guarded (EXC_GUARD). But that is very challenging to change.
//

int
savefd(int from, int ofd)
{
	int newfd;
	int err;

	newfd = fcntl(from, F_DUPFD, 10);

 /* In case it breaks again, here is a replacement for F_DUPFD: */
	/* newfd = -1;
	struct rlimit limitFilesOpen;
    // Store the maximum number of file descriptors allowed:
    getrlimit(RLIMIT_NOFILE, &limitFilesOpen);
	for (int tmpfd = 10; tmpfd < limitFilesOpen.rlim_cur; tmpfd++) {
		errno = 0;
		int flags = fcntl(tmpfd, F_GETFD, 0);
		if ((flags == -1) && errno) {
			// first file descriptor not open:
			newfd = tmpfd;
			break;
		}
	}
	if (newfd > 0) {
		// iOS 26: this line crashes whether I use fcntl or dup2.
		// fcntl(from, F_DUPFD, newfd);
		dup2(from, newfd);
	}
*/
	err = newfd < 0 ? errno : 0;
	if (err != EBADF) {
#if TARGET_OS_IPHONE
		// if ((ofd >= 3) && (ofd != fileno(thread_stdin)) && (ofd != fileno(thread_stdout)) && (ofd != fileno(thread_stderr)))
		if (ofd >= 3)
#endif
		close(ofd);
		if (err)
			sh_error("%d: %s", from, strerror(err));
		else
			fcntl(newfd, F_SETFD, FD_CLOEXEC);
	}

	return newfd;
}


int
redirectsafe(union node *redir, int flags)
{
	int err;
	volatile int saveint;
	struct jmploc *volatile savehandler = handler;
	struct jmploc jmploc;

	SAVEINT(saveint);
	if (!(err = setjmp(jmploc.loc) * 2)) {
		handler = &jmploc;
		redirect(redir, flags);
	}
	handler = savehandler;
	if (err && exception != EXERROR)
		longjmp(handler->loc, 1);
	RESTOREINT(saveint);
	return err;
}


void unwindredir(struct redirtab *stop)
{
	while (redirlist != stop)
		popredir(0);
}


static void
push_redir_frame(void)
{
	struct redirtab *frame = ckmalloc(sizeof *frame);

	frame->next = redirlist;
	for (int i = 0; i < 10; i++)
		frame->renamed[i] = EMPTY;
	redirlist = frame;
}

struct redirtab *pushredir(union node *redir)
{
	struct redirtab *stop = redirlist;

	if (redir)
		push_redir_frame();
	return stop;
}

#if TARGET_OS_IPHONE
void
pushsubshellredir(void)
{
	push_redir_frame();
	/* exec can discard its own undo frame. Work on copies so an
	 * enclosing redirect can keep using its original descriptor numbers. */
	for (int fd = 0; fd < 10; fd++) {
		int original = shell_fds[fd];
		int working = original < 0 ? original : copy_redir_fd(fd, original);

		replace_shell_fd(redirlist, fd, working);
	}
}
#endif
