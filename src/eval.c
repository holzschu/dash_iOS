/*-
 * Copyright (c) 1993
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

#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>

/*
 * Evaluate a command.
 */

#include "init.h"
#include "main.h"
#include "shell.h"
#include "nodes.h"
#include "syntax.h"
#include "expand.h"
#include "parser.h"
#include "jobs.h"
#include "eval.h"
#include "builtins.h"
#include "options.h"
#include "exec.h"
#include "redir.h"
#include "input.h"
#include "output.h"
#include "trap.h"
#include "var.h"
#include "memalloc.h"
#include "error.h"
#include "show.h"
#include "mystring.h"
#ifndef SMALL
#include "myhistedit.h"
#endif
#if TARGET_OS_IPHONE
#include <sys/wait.h>
#include "ios_error.h"
#include <dlfcn.h>
extern int ashell_register_owned_streams(FILE *, FILE *, FILE *, void **);
extern void ashell_unregister_owned_streams(void **);
#define EV_NOFORK 4 /* don't wait after starting a command -- required for pipes */
#define EV_PIPE_EXEC 8 /* an exec can replace this deferred pipeline stage */
#include <fcntl.h>
#include "cd.h"
#define EXPIPE 5 /* End only the inline producer after its pipe loses the reader. */
static FILE *pipeline_stdout;
static volatile struct pipeline_job {
	int pid;
	int previous;
} *pipeline_job;

static void
wait_cancelled_command(void *argument)
{
	int previous;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
	ios_waitpid(*(int *)argument);
	pthread_setcancelstate(previous, NULL);
}

static int
pipeline_waitpid(int pid)
{
	int status;
	// A cancelled shell must join its child before closing borrowed pipe streams.
	pthread_cleanup_push(wait_cancelled_command, &pid);
	ios_full_waitpid(pid, &status, 0);
	pthread_cleanup_pop(0);
	return WEXITSTATUS(status);
}
#endif


int evalskip;			/* set if we are skipping commands */
STATIC int skipcount;		/* number of levels to skip */
MKINIT int loopnest;		/* current loop nesting level */
static int funcline;		/* starting line number of current function, or 0 if not in a function */


char *commandname;
int exitstatus;			/* exit status of last command */
int back_exitstatus;		/* exit status of backquoted command */
int savestatus = -1;		/* exit status of last command outside traps */


#if !defined(__alpha__) || (defined(__GNUC__) && __GNUC__ >= 3)
STATIC
#endif
void evaltreenr(union node *, int) __attribute__ ((__noreturn__));
STATIC int evalloop(union node *, int);
STATIC int evalfor(union node *, int);
STATIC int evalcase(union node *, int);
STATIC int evalsubshell(union node *, int);
STATIC void expredir(union node *);
STATIC int evalpipe(union node *, int);
#ifdef notyet
STATIC int evalcommand(union node *, int, struct backcmd *);
#else
STATIC int evalcommand(union node *, int);
#endif
STATIC int evalbltin(const struct builtincmd *, int, char **, int);
STATIC int evalfun(struct funcnode *, int, char **, int);
STATIC void prehash(union node *);
STATIC int eprintlist(struct output *, struct strlist *, int);
STATIC int bltincmd(int, char **);
#if TARGET_OS_IPHONE
static void restore_command_streams(FILE *, FILE *, FILE *, FILE *, FILE *, FILE *);
#endif


STATIC const struct builtincmd bltin = {
	.name = nullstr,
	.builtin = bltincmd,
	.flags = BUILTIN_REGULAR,
};


#if !TARGET_OS_IPHONE
#define EV_PIPE_EXEC 0
#endif

/* Flags inherited by evaluation in the same shell context. */
#define EV_CONTEXT (EV_TESTED | EV_PIPE_EXEC)


/*
 * Called to reset things after an exception.
 */

#ifdef mkinit
INCLUDE "eval.h"

EXITRESET {
	if (savestatus >= 0) {
		if (exception == EXEXIT || evalskip == SKIPFUNCDEF)
			exitstatus = savestatus;
		savestatus = -1;
	}
	evalskip = 0;
	loopnest = 0;
}
#endif



/*
 * The eval commmand.
 */

static int evalcmd(int argc, char **argv, int flags)
{
        char *p;
        char *concat;
        char **ap;

        if (argc > 1) {
                p = argv[1];
                if (argc > 2) {
                        STARTSTACKSTR(concat);
                        ap = argv + 2;
                        for (;;) {
                        	concat = stputs(p, concat);
                                if ((p = *ap++) == NULL)
                                        break;
                                STPUTC(' ', concat);
                        }
                        STPUTC('\0', concat);
                        p = grabstackstr(concat);
                }
                return evalstring(p, flags & EV_CONTEXT);
        }
        return 0;
}


/*
 * Execute a command or commands contained in a string.
 */

int
evalstring(char *s, int flags)
{
	union node *n;
	struct stackmark smark;
	int status;

	s = sstrdup(s);
	setinputstring(s);
	setstackmark(&smark);

	
	status = 0;
	for (; (n = parsecmd(0)) != NEOF; popstackmark(&smark)) {
		int i;

		i = evaltree(n, flags & ~(parser_eof() ? 0 : EV_EXIT));
		if (n)
			status = i;

		if (evalskip)
			break;
	}
	popstackmark(&smark);
	popfile();
	stunalloc(s);

	return status;
}



#if TARGET_OS_IPHONE
/* The worker owns command stdin; Dash owns evaluation and error unwinding.
 * Resolve the optional ABI only in socket panes. Ordinary a-Shell evaluation
 * and explicit redirections retain their existing paths.
 */
/* Each stock interpreter slot has one active command. TLS would pin this
 * dylib in dyld and break the stock unload/reset between invocations.
 */
static unsigned socket_background_input;
static int compound_redirects_input;
static unsigned local_stream_scopes;

struct exec_input {
	FILE *previous;
	FILE *stream;
	void *registration;
};

static void
restore_exec_input(void *argument)
{
	struct exec_input *input = argument;

	thread_stdin = input->previous;
	local_stream_scopes--;
	ashell_unregister_owned_streams(&input->registration);
	fclose(input->stream);
}

/* Scope the exec input to one command. A temporary redirect can still
 * replace it, and native children must finish before we close the stream.
 */
static int
eval_exec_input(int (*evaluate)(union node *, int), union node *n, int flags,
		FILE *stream)
{
	struct exec_input input = { .previous = thread_stdin, .stream = stream };
	struct jmploc frame;
	struct jmploc *saved_handler = handler;
	int raised, status;
	int error, cancelstate;

	error = ashell_register_owned_streams(stream, stream, stream, &input.registration);
	if (error) {
		fclose(stream);
		sh_error("cannot keep exec input open: %s", strerror(error));
	}
	local_stream_scopes++;
	pthread_cleanup_push(restore_exec_input, &input);
	thread_stdin = stream;
	raised = setjmp(frame.loc);
	if (!raised) {
		handler = &frame;
		status = evaluate(n, flags);
	}
	handler = saved_handler;
	/* Unregister can wait for borrowers. Keep cleanup armed across the
	 * wait, then close the stream before accepting another cancellation. */
	ashell_unregister_owned_streams(&input.registration);
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
	pthread_cleanup_pop(1);
	pthread_setcancelstate(cancelstate, NULL);
	if (raised)
		longjmp(saved_handler->loc, raised);
	return status;
}

static int
socket_eval_input(int (*evaluate)(union node *, int), union node *n, int flags)
{
	const char *socket_input = getenv("ASHELL_IOS_SOCKET_INPUT");
	int (*begin)(FILE **, void **);
	int (*finish)(void *);
	struct jmploc frame;
	struct jmploc *saved_handler;
	FILE *saved_input;
	void *lease = NULL;
	unsigned background;
	int error, raised, status;

	if (n->type == NCMD && !(flags & EV_NOFORK)) {
		FILE *stream = open_exec_stdin();

		if (stream)
			return eval_exec_input(evaluate, n, flags, stream);
	}

	if (compound_redirects_input || !socket_input || strcmp(socket_input, "1"))
		return evaluate(n, flags);
	begin = dlsym(RTLD_DEFAULT, "ashell_pane_begin_foreground_input");
	finish = dlsym(RTLD_DEFAULT, "ashell_pane_end_foreground_input");
	if (!begin || !finish)
		return evaluate(n, flags);

	background = socket_background_input;
	if (n->type == NBACKGND || (n->type == NPIPE && n->npipe.backgnd))
		socket_background_input++;
	saved_input = thread_stdin;
	if (!socket_background_input && !(flags & (EV_NOFORK | EV_PIPE_EXEC)) &&
	    (n->type == NCMD || n->type == NPIPE)) {
		error = begin(&thread_stdin, &lease);
		if (error) {
			socket_background_input = background;
			sh_error("cannot prepare pane command input: %s", strerror(error));
		}
	}

	/* All shell exceptions, including builtin read/eval and failed redirects,
	 * must retire the lease before the caller's existing handler runs.
	 */
	saved_handler = handler;
	raised = setjmp(frame.loc);
	if (!raised) {
		handler = &frame;
		status = evaluate(n, flags);
	}
	handler = saved_handler;
	socket_background_input = background;
	if (lease) {
		thread_stdin = saved_input;
		error = finish(lease);
	} else {
		error = 0;
	}
	if (raised)
		longjmp(saved_handler->loc, raised);
	if (error)
		sh_error("cannot retire pane command input: %s", strerror(error));
	return status;
}

/* Publish before dispatch: a nested shell can start its own child before
 * ios_execve returns. Negative PIDs identify shell waiters, never targets.
 */
static int
socket_foreground_pid(int pid)
{
	int (*exchange)(int);
	/* The main terminal also needs the job PID to route Ctrl-C. */
	exchange = dlsym(RTLD_DEFAULT, "ashell_pane_exchange_foreground_pid");
	return exchange ? exchange(pid) : 0;
}

static int
socket_exec_command(char **argv, char **envp)
{
	int pid = ios_fork();
	const char *name = strrchr(argv[0], '/');
	int previous;
	int status;

	name = name ? name + 1 : argv[0];
	previous = socket_foreground_pid(!strcmp(name, "dash") || !strcmp(name, "sh") ? -pid : pid);
	ios_execve(argv[0], argv, envp);
	status = pipeline_waitpid(pid);
	socket_foreground_pid(previous);
	return status;
}

static void
pipeline_exec_command(char **argv, char **envp)
{
	/* ios_fork holds the PID lock until exec registers the command.
	 * A missing reader must never reserve a PID. */
	if (pipeline_job && pipeline_job->pid < 0) {
		pipeline_job->pid = ios_fork();
		pipeline_job->previous = socket_foreground_pid(pipeline_job->pid);
	}
	ios_execve(argv[0], argv, envp);
}

/* A local registration waits for borrowers when its scope ends. Give
 * the deferred child its own streams so the stage can unwind before the
 * producer starts. Activate command-specific redirects before copying. */
static int
stage_deferred_exec_streams(void)
{
	FILE *borrowed_stdin = thread_stdin;
	FILE *borrowed_stdout = thread_stdout;
	FILE *borrowed_stderr = thread_stderr;
	FILE *input = NULL, *output = NULL, *error = NULL;
	FILE *closed_input = NULL;
	void (*exchange)(FILE **);
	int copies[3];
	int fd, first = 0, result = 0;

	ios_activateChildStreams(&input, &output, &error);
	exchange = input && fileno(thread_stdin) < 0 ?
		dlsym(RTLD_DEFAULT, "ios_exchangeChildStreams") : NULL;
	if (exchange) {
		/* The pending closed FILE already belongs to the deferred child. */
		closed_input = thread_stdin;
		thread_stdin = input;
		input = NULL;
		first = 1;
	}
	FILE *streams[] = { thread_stdin, thread_stdout, thread_stderr };
	for (fd = first; fd < 3; fd++) {
		copies[fd] = fcntl(fileno(streams[fd]), F_DUPFD_CLOEXEC, 10);
		if (copies[fd] < 0) {
			result = errno;
			break;
		}
	}
	restore_command_streams(input, output, error,
				borrowed_stdin, borrowed_stdout, borrowed_stderr);

	for (int i = first; i < fd; i++) {
		if (!result && ios_dup2(copies[i], i) < 0)
			result = errno;
		if (result)
			close(copies[i]);
	}
	if (closed_input) {
		if (result)
			fclose(closed_input);
		else
			stage_child_input(exchange, closed_input);
	}
	return result;
}

struct compound_redirection {
	FILE *input, *output, *error;
	FILE *borrowed_stdin, *borrowed_stdout, *borrowed_stderr;
	void *registration;
	int activated;
	int previous_input_redirect;
};

static void
finish_compound_redirection(void *argument)
{
	struct compound_redirection *redirect = argument;

	/* Setup may have staged one stream before a later redirect failed. */
	if (!redirect->activated)
		ios_activateChildStreams(&redirect->input, &redirect->output, &redirect->error);
	if (redirect->registration) {
		local_stream_scopes--;
		ashell_unregister_owned_streams(&redirect->registration);
	}
	restore_command_streams(redirect->input, redirect->output, redirect->error,
				redirect->borrowed_stdin, redirect->borrowed_stdout, redirect->borrowed_stderr);
	compound_redirects_input = redirect->previous_input_redirect;
}

static int
eval_compound_redirection(union node *body, union node *redirs, int flags,
			  struct compound_redirection *redirect)
{
	struct jmploc frame;
	struct jmploc *saved_handler = handler;
	struct redirtab *redir_stop = pushredir(redirs);
	int raised, status = 0, saveint, cancelstate;
	int redir_flags = REDIR_PUSH;

	if (!(flags & EV_NOFORK))
		redir_flags |= REDIR_USE_EXEC_STDIN;
	redirect->borrowed_stdin = thread_stdin;
	redirect->borrowed_stdout = thread_stdout;
	redirect->borrowed_stderr = thread_stderr;
	redirect->previous_input_redirect = compound_redirects_input;
	SAVEINT(saveint);
	pthread_cleanup_push(finish_compound_redirection, redirect);
	raised = setjmp(frame.loc);
	if (!raised) {
		handler = &frame;
		status = redirectsafe(redirs, redir_flags);
		if (!status) {
			/* The whole group owns the streams; native children borrow them. */
			ios_activateChildStreams(&redirect->input, &redirect->output, &redirect->error);
			redirect->activated = 1;
			if (redirect->input) {
				/* A deferred exec gets a new FILE on the same descriptor.
				 * Keep unread pipe bytes out of this scope's stdio buffer. */
				if ((flags & EV_PIPE_EXEC) && lseek(fileno(thread_stdin), 0, SEEK_CUR) < 0 &&
				    setvbuf(thread_stdin, NULL, _IONBF, 0) != 0)
					sh_error("cannot disable buffering on compound input");
				use_redirected_stdin();
				compound_redirects_input = 1;
			}
			if (redirect->input || redirect->output || redirect->error) {
				int error = ashell_register_owned_streams(thread_stdin, thread_stdout,
									thread_stderr, &redirect->registration);
				if (error)
					sh_error("cannot keep compound redirections open: %s", strerror(error));
				local_stream_scopes++;
			}
			/* In a bare list the final native reader must be dispatched
			 * before the producer, just like a single-command stage. */
			status = evaltree(body, redirs ? flags & EV_CONTEXT : flags);
		}
	}
	INTOFF;
	unwindredir(redir_stop);
	handler = saved_handler;
	if (redirect->registration) {
		ashell_unregister_owned_streams(&redirect->registration);
		local_stream_scopes--;
	}
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
	pthread_cleanup_pop(1);
	pthread_setcancelstate(cancelstate, NULL);
	RESTOREINT(saveint);
	if (raised)
		longjmp(saved_handler->loc, raised);
	return status;
}
#endif

/*
 * Evaluate a parse tree.  The value is left in the global variable
 * exitstatus.
 */

int
evaltree(union node *n, int flags)
{
	int checkexit = 0;
	int (*evalfn)(union node *, int);
	struct stackmark smark;
	unsigned isor;
	int status = 0;

	// Native iOS commands are pthreads; builtin-only loops have no blocking syscall.
#if TARGET_OS_IPHONE
	pthread_testcancel();
	if (pipeline_stdout && ferror(pipeline_stdout)) {
		exitstatus = 128 + SIGPIPE;
		exraise(EXPIPE);
	}
#endif
	setstackmark(&smark);

	if (n == NULL) {
		TRACE(("evaltree(NULL) called\n"));
		goto out;
	}

	dotrap();

#ifndef SMALL
	displayhist = 1;	/* show history substitutions done with fc */
#endif
	TRACE(("pid %d, evaltree(%p: %d, %d) called\n",
	   getpid(), n, n->type, flags));
	switch (n->type) {
	default:
#ifdef DEBUG
		out1fmt("Node type = %d\n", n->type);
#ifndef USE_GLIBC_STDIO
		flushout(out1);
#endif
		break;
#endif
	case NNOT:
		status = !evaltree(n->nnot.com, EV_TESTED | (flags & EV_PIPE_EXEC));
		goto setstatus;
	case NREDIR:
		errlinno = lineno = n->nredir.linno;
		if (funcline)
			lineno -= funcline - 1;
		expredir(n->nredir.redirect);
#if TARGET_OS_IPHONE
		status = eval_compound_redirection(n->nredir.n, n->nredir.redirect, flags, &(struct compound_redirection){0});
#else
		pushredir(n->nredir.redirect);
		status = redirectsafe(n->nredir.redirect, REDIR_PUSH) ?:
			 evaltree(n->nredir.n, flags & EV_TESTED);
		if (n->nredir.redirect)
			popredir(0);
#endif
		goto setstatus;
	case NCMD:
		evalfn = evalcommand;
checkexit:
		checkexit = ~flags & EV_TESTED;
		goto calleval;
	case NFOR:
		evalfn = evalfor;
		goto calleval;
	case NWHILE:
	case NUNTIL:
		evalfn = evalloop;
		goto calleval;
	case NSUBSHELL:
	case NBACKGND:
		evalfn = evalsubshell;
		goto checkexit;
	case NPIPE:
		evalfn = evalpipe;
		goto checkexit;
	case NCASE:
		evalfn = evalcase;
		goto calleval;
	case NAND:
	case NOR:
	case NSEMI:
#if NAND + 1 != NOR
#error NAND + 1 != NOR
#endif
#if NOR + 1 != NSEMI
#error NOR + 1 != NSEMI
#endif
		isor = n->type - NAND;
		status = evaltree(n->nbinary.ch1,
				  (flags | ((isor >> 1) - 1)) & EV_CONTEXT);
		if ((!status) == isor || evalskip)
			break;
		n = n->nbinary.ch2;
evaln:
		evalfn = evaltree;
calleval:
#if TARGET_OS_IPHONE
		if (n->type == NCMD || n->type == NPIPE || n->type == NBACKGND)
			status = socket_eval_input(evalfn, n, flags);
		else
#endif
		status = evalfn(n, flags);
		goto setstatus;
	case NIF:
		status = evaltree(n->nif.test, EV_TESTED | (flags & EV_PIPE_EXEC));
		if (evalskip)
			break;
		if (!status) {
			n = n->nif.ifpart;
			goto evaln;
		} else if (n->nif.elsepart) {
			n = n->nif.elsepart;
			goto evaln;
		}
		status = 0;
		goto setstatus;
	case NDEFUN:
		defun(n);
setstatus:
		exitstatus = status;
		break;
	}
out:
	dotrap();

	if (eflag && checkexit && status)
		goto exexit;

	if (flags & EV_EXIT) {
exexit:
		exraise(EXEND);
	}

	popstackmark(&smark);
	return exitstatus;
}


#if !defined(__alpha__) || (defined(__GNUC__) && __GNUC__ >= 3)
STATIC
#endif
void evaltreenr(union node *n, int flags)
#ifdef HAVE_ATTRIBUTE_ALIAS
	__attribute__ ((alias("evaltree")));
#else
{
	evaltree(n, flags);
	abort();
}
#endif


static int skiploop(void)
{
	int skip = evalskip;

	switch (skip) {
	case 0:
		break;

	case SKIPBREAK:
	case SKIPCONT:
		if (likely(--skipcount <= 0)) {
			evalskip = 0;
			break;
		}

		skip = SKIPBREAK;
		break;
	}

	return skip;
}


STATIC int
evalloop(union node *n, int flags)
{
	int skip;
	int status;

	loopnest++;
	status = 0;
	flags &= EV_CONTEXT;
	do {
		int i;

		i = evaltree(n->nbinary.ch1, EV_TESTED | (flags & EV_PIPE_EXEC));
		skip = skiploop();
		if (skip == SKIPFUNC)
			status = i;
		if (skip)
			continue;
		if (n->type != NWHILE)
			i = !i;
		if (i != 0)
			break;
		status = evaltree(n->nbinary.ch2, flags);
		skip = skiploop();
	} while (!(skip & ~SKIPCONT));
	loopnest--;

	return status;
}



STATIC int
evalfor(union node *n, int flags)
{
	struct arglist arglist;
	union node *argp;
	struct strlist *sp;
	int status;

	errlinno = lineno = n->nfor.linno;
	if (funcline)
		lineno -= funcline - 1;

	arglist.lastp = &arglist.list;
	for (argp = n->nfor.args ; argp ; argp = argp->narg.next) {
		expandarg(argp, &arglist, EXP_FULL | EXP_TILDE);
	}
	*arglist.lastp = NULL;

	status = 0;
	loopnest++;
	flags &= EV_CONTEXT;
	for (sp = arglist.list ; sp ; sp = sp->next) {
		setvar(n->nfor.var, sp->text, 0);
		status = evaltree(n->nfor.body, flags);
		if (skiploop() & ~SKIPCONT)
			break;
	}
	loopnest--;

	return status;
}



STATIC int
evalcase(union node *n, int flags)
{
	union node *cp;
	union node *patp;
	struct arglist arglist;
	int status = 0;

	errlinno = lineno = n->ncase.linno;
	if (funcline)
		lineno -= funcline - 1;

	arglist.lastp = &arglist.list;
	expandarg(n->ncase.expr, &arglist, EXP_TILDE);
	for (cp = n->ncase.cases ; cp && evalskip == 0 ; cp = cp->nclist.next) {
		for (patp = cp->nclist.pattern ; patp ; patp = patp->narg.next) {
			if (casematch(patp, arglist.list->text)) {
				/* Ensure body is non-empty as otherwise
				 * EV_EXIT may prevent us from setting the
				 * exit status.
				 */
				if (evalskip == 0 && cp->nclist.body) {
					status = evaltree(cp->nclist.body,
							  flags);
				}
				goto out;
			}
		}
	}
out:
	return status;
}



#if TARGET_OS_IPHONE
static struct shparam
copy_shell_params(void)
{
	struct shparam params = shellparam;

	/* shift edits the vector and may free its strings if it owns them. */
	params.p = stalloc((params.nparam + 1) * sizeof *params.p);
	for (int i = 0; i < params.nparam; i++)
		params.p[i] = shellparam.p[i];
	params.p[params.nparam] = NULL;
	params.malloc = 0;
	return params;
}
#endif

/*
 * Kick off a subshell to evaluate a tree.
 */

STATIC int
evalsubshell(union node *n, int flags)
{
	struct job *jp = NULL;
	int backgnd = (n->type == NBACKGND);
	int status;

	errlinno = lineno = n->nredir.linno;
	if (funcline)
		lineno -= funcline - 1;

	expredir(n->nredir.redirect);
#if TARGET_OS_IPHONE
	/* Inline iOS subshells need a local exit and redirection boundary. */
	struct jmploc jmploc;
	struct jmploc *savehandler = handler;
	struct stackmark smark;
	struct shparam saveparam = shellparam;
	struct parsefile *file_stop = parsefile;
	struct localvar_list *localvar_stop = pushlocalvars(0);
	struct redirtab *redir_stop = pushredir(NULL);
	int savesavestatus = savestatus;
	int saveevalskip = evalskip;
	int saveloopnest = loopnest;
	int saveint;
	int e;

	SAVEINT(saveint);
	setstackmark(&smark);
	shellparam = copy_shell_params();
	pushdir();
	if ((e = setjmp(jmploc.loc))) {
		status = exception == EXEXIT && savestatus >= 0 ? savestatus : exitstatus;
	} else {
		handler = &jmploc;
		pushsubshellvars();
		pushsubshellredir();
		loopnest = 0;
		if (n->nredir.redirect)
			status = eval_compound_redirection(n->nredir.n, n->nredir.redirect, flags, &(struct compound_redirection){0});
		else
			status = evaltree(n->nredir.n, flags & EV_CONTEXT);
	}
	INTOFF;
	unwindredir(redir_stop);
	unwindfiles(file_stop);
	unwindlocalvars(localvar_stop);
	freeparam(&shellparam);
	shellparam = saveparam;
	int direrr = popdir();
	popstackmark(&smark);
	savestatus = savesavestatus;
	evalskip = saveevalskip;
	loopnest = saveloopnest;
	handler = savehandler;
	RESTOREINT(saveint);
	if (direrr)
		sh_error("cannot restore subshell directory");
	if (e && exception != EXEXIT && exception != EXEND)
		longjmp(handler->loc, 1);
	return status;
#else
	INTOFF;
	// iOS: experimental, try without fork here:
	if ((!backgnd && flags & EV_EXIT && !have_traps()) || TARGET_OS_IPHONE) {
		forkreset();
		goto nofork;
	}
	jp = makejob(n, 1);
	if (forkshell(jp, n, backgnd) == 0) {
		flags |= EV_EXIT;
		if (backgnd)
			flags &=~ EV_TESTED;
nofork:
		INTON;
		redirect(n->nredir.redirect, 0);
#if !TARGET_OS_IPHONE
		evaltreenr(n->nredir.n, flags;
#else
		evaltree(n->nredir.n, flags);
		exitstatus = ios_getCommandStatus();
#endif
		/* never returns */
	}
	status = 0;
	if (! backgnd)
		status = waitforjob(jp);
	INTON;
	return status;
#endif
}



#if TARGET_OS_IPHONE

struct pipeline_producer {
	FILE *input, *output, *error;
	FILE *previous_output;
	struct nodelist **commands;
};

static void
finish_pipeline_producer(void *argument)
{
	struct pipeline_producer *producer = argument;
	if (!producer)
		return;
	pipeline_stdout = producer->previous_output;
	if (producer->output) {
		fflush(thread_stdout);
		fclose(thread_stdout);
		thread_stdout = producer->output;
	}
	if (producer->input)
		thread_stdin = producer->input;
	if (producer->error)
		thread_stderr = producer->error;
	free(producer->commands);
}

/* An undispatched stage can leave pipe endpoints and redirections pending.
 * Close them before another stage can inherit them or wait for EOF. */
static void
discard_pipeline_streams(void)
{
	FILE *borrowed_stdin = thread_stdin;
	FILE *borrowed_stdout = thread_stdout;
	FILE *borrowed_stderr = thread_stderr;
	FILE *input = NULL, *output = NULL, *error = NULL;

	ios_activateChildStreams(&input, &output, &error);
	restore_command_streams(input, output, error,
				borrowed_stdin, borrowed_stdout, borrowed_stderr);
}

/* Inline stages share the interpreter but unwind their shell state before
 * the next stage or the pipeline caller resumes. */
static int
eval_pipeline_stage(union node *command, int flags, struct pipeline_producer *producer, int isolate)
{
	struct jmploc frame;
	struct jmploc *saved_handler = handler;
	struct stackmark smark;
	struct shparam saveparam = shellparam;
	struct parsefile *file_stop = parsefile;
	struct localvar_list *localvar_stop = pushlocalvars(0);
	struct redirtab *redir_stop = pushredir(NULL);
	int saveevalskip = evalskip;
	int saveloopnest = loopnest;
	volatile int directory_scope = 0;
	int direrr = 0;
	int saveint;
	int raised, status;

	SAVEINT(saveint);
	setstackmark(&smark);
	pthread_cleanup_push(finish_pipeline_producer, producer);
	raised = setjmp(frame.loc);
	if (!raised) {
		handler = &frame;
		if (isolate) {
			INTOFF;
			struct shparam params = copy_shell_params();
			pushdir();
			shellparam = params;
			directory_scope = 1;
			INTON;
			pushsubshellvars();
			pushsubshellredir();
			/* A consumer starts with its pipeline input. */
			if (!producer)
				use_redirected_stdin();
		}
		/* An unredirected list has no NREDIR node. Keep the stage's
		 * pipe open across builtins until the final command takes it. */
		if (!producer && (command->type == NSEMI || command->type == NAND || command->type == NOR))
			status = eval_compound_redirection(command, NULL, flags, &(struct compound_redirection){0});
		else
			status = evaltree(command, flags);
	} else {
		status = exitstatus;
	}
	handler = saved_handler;
	INTOFF;
	unwindredir(redir_stop);
	unwindfiles(file_stop);
	unwindlocalvars(localvar_stop);
	if (directory_scope) {
		freeparam(&shellparam);
		shellparam = saveparam;
		direrr = popdir();
	}
	popstackmark(&smark);
	evalskip = saveevalskip;
	loopnest = saveloopnest;
	RESTOREINT(saveint);
	/* Publish the producer's EOF before waiting for a consumer. */
	pthread_cleanup_pop(1);
	if (direrr)
		sh_error("cannot restore pipeline stage directory");
	if (raised && exception != EXEND && !(producer && exception == EXPIPE))
		longjmp(saved_handler->loc, raised);
	return status;
}

static void
eval_pipeline_producer(struct nodelist **commands, int flags)
{
	struct pipeline_producer producer = { .commands = commands, .previous_output = pipeline_stdout };
	struct cmdentry entry;
	union node *command = commands[0]->n;
	int owned = 0;

	/* Let ios_system own a simple external producer's pending pipe. Activating
	 * it here would borrow it to the child and postpone EOF until after the
	 * synchronous WebAssembly queue has already started the consumer.
	 */
	if (command->type == NCMD && command->ncmd.args &&
	    goodname(command->ncmd.args->narg.text)) {
		find_command(command->ncmd.args->narg.text, &entry, 0, pathval());
		owned = entry.cmdtype == CMDNORMAL;
	}
	/* Keep the producer streams active across the entire syntax tree. */
	if (!owned)
		ios_activateChildStreams(&producer.input, &producer.output, &producer.error);
	pipeline_stdout = producer.output ? thread_stdout : NULL;
	eval_pipeline_stage(command, flags & ~(EV_NOFORK | EV_PIPE_EXEC), &producer, !owned);
}
#endif

/*
 * Compute the names of the files in a redirection list.
 */

STATIC void
expredir(union node *n)
{
	union node *redir;

	for (redir = n ; redir ; redir = redir->nfile.next) {
		struct arglist fn;
		fn.lastp = &fn.list;
		switch (redir->type) {
		case NFROMTO:
		case NFROM:
		case NTO:
		case NCLOBBER:
		case NAPPEND:
			expandarg(redir->nfile.fname, &fn, EXP_TILDE | EXP_REDIR);
			redir->nfile.expfname = fn.list->text;
			break;
		case NFROMFD:
		case NTOFD:
			if (redir->ndup.vname) {
				expandarg(redir->ndup.vname, &fn, EXP_TILDE | EXP_REDIR);
				fixredir(redir, fn.list->text, 1);
			}
			break;
		}
	}
}



/*
 * Evaluate a pipeline.  All the processes in the pipeline are children
 * of the process creating the pipeline.  (This differs from some versions
 * of the shell, which make the last process in a pipeline the parent
 * of all the rest.)
 */
#if TARGET_OS_IPHONE
struct pipeline_setup {
	struct nodelist **commands;
	int writer;
};

static void
cancel_pipeline_setup(void *argument)
{
	volatile struct pipeline_setup *setup = argument;
	if (setup->writer >= 0)
		close(setup->writer);
	free(setup->commands);
}

extern void ios_IsMainThread(int value);
#endif

STATIC int
evalpipe(union node *n, int flags)
{
	struct job *jp;
	struct nodelist *lp;
	int pipelen;
	int prevfd;
	int pip[2];
	int status = 0;

	TRACE(("evalpipe(0x%lx) called\n", (long)n));
	pipelen = 0;
	for (lp = n->npipe.cmdlist ; lp ; lp = lp->next)
		pipelen++;
#if !TARGET_OS_IPHONE
	flags |= EV_EXIT;
	INTOFF;
	jp = makejob(n, pipelen);
	prevfd = -1;
	for (lp = n->npipe.cmdlist ; lp ; lp = lp->next) {
		prehash(lp->n);
		pip[1] = -1;
		if (lp->next) {
			if (pipe(pip) < 0) {
				close(prevfd);
				sh_error("Pipe call failed");
			}
		}
		if (forkshell(jp, lp->n, n->npipe.backgnd) == 0) {
			INTON;
			if (pip[1] >= 0) {
				close(pip[0]);
			}
			if (prevfd > 0) {
				dup2(prevfd, 0);
				close(prevfd);
			}
			if (pip[1] > 1) {
				dup2(pip[1], 1);
				close(pip[1]);
			}
			evaltreenr(lp->n, flags);
			/* never returns */
		}
		if (prevfd >= 0)
			close(prevfd);
		prevfd = pip[0];
		close(pip[1]);
	}
	if (n->npipe.backgnd == 0) {
		status = waitforjob(jp);
		TRACE(("evalpipe:  job done exit status %d\n", status));
	}
	INTON;
#else
	// iOS: I need to go through the pipes in reverse order. 
	// So I store them in an array:
	struct nodelist **lplist = malloc(pipelen * sizeof(struct nodelist*));
	int i  = 0; 
	for (lp = n->npipe.cmdlist ; lp ; lp = lp->next) {
		lplist[i] = lp;
		i++;
	}
	flags &= ~EV_EXIT; // do not exit after each command
	// Try: call all commands, but wait for last one in the pipe. 
	// Question is: how? make evaltree return pid, wait for all pid? 
	// TODO (may 2023): This creates issues when a command is piped into a subshell. 
	// Keep the stream ordering, start commands in order, wait for the last one to end.
	ios_IsMainThread(0);
	int interactiveStatusBefore = ios_storeInteractive(); // store interactive status.
	volatile struct pipeline_job job = { .pid = -1 };
	volatile struct pipeline_job *outer = pipeline_job;
	volatile int last_status = -1;
	pipeline_job = &job;
	volatile struct pipeline_setup setup = { lplist, -1 };
	int raised;
	struct jmploc frame;
	struct jmploc *saved_handler = handler;
	pthread_cleanup_push(cancel_pipeline_setup, (void *)&setup);
	raised = setjmp(frame.loc);
	if (!raised) {
		handler = &frame;
		for (int j = pipelen - 1; j >= 1; j--) {
			if (pipe(pip) < 0) {
				sh_error("Pipe call failed");
			}
			setup.writer = pip[1];
			// Create stdin for the command:
			ios_dup2(pip[0], STDIN_FILENO); // sets child_stdin
			/* The pipeline's final status controls errexit. */
			int stage_flags = flags | EV_NOFORK | EV_PIPE_EXEC;
			if (j != pipelen - 1)
				stage_flags |= EV_TESTED;
			int result = eval_pipeline_stage(lplist[j]->n, stage_flags, NULL, 1);
			if (j == pipelen - 1 && job.pid < 0)
				last_status = result;
			discard_pipeline_streams();
			// Create stdout for the next command:
			ios_dup2(pip[1], STDOUT_FILENO);
			setup.writer = -1;
		}
		setup.commands = NULL; /* The producer takes ownership. */
		eval_pipeline_producer(lplist, flags);
		/* A failed redirect can return without dispatching the producer. */
		discard_pipeline_streams();
		/* A later producer may already have overwritten the session status. */
		status = job.pid >= 0 ? pipeline_waitpid(job.pid) : 0;
		if (last_status >= 0)
			status = last_status;
	} else {
		int saved_status = exitstatus;
		int producer_error = !setup.commands && exception == EXERROR;
		handler = saved_handler;
		/* Publish EOF before waiting for a started native consumer. Restore the
		 * pane's cancellation target and mode only after that consumer exits. */
		discard_pipeline_streams();
		if (setup.writer >= 0) {
			int cancelstate;
			pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
			close(setup.writer);
			setup.writer = -1;
			pthread_setcancelstate(cancelstate, NULL);
		}
		if (job.pid >= 0) {
			int result = pipeline_waitpid(job.pid);
			if (producer_error && last_status < 0)
				saved_status = result;
		}
		if (producer_error && last_status >= 0)
			saved_status = last_status;
		exitstatus = saved_status;
	}
	pthread_cleanup_pop(1);
	handler = saved_handler;
	pipeline_job = outer;
	if (job.pid >= 0)
		socket_foreground_pid(job.previous);
	// restore "interactive" status
	if (interactiveStatusBefore) 
		ios_startInteractive(); 
	else
		ios_stopInteractive();
	if (raised)
		longjmp(saved_handler->loc, 1);
#endif
	return status;
}



#if TARGET_OS_IPHONE
struct substitution_streams {
	FILE *output, *capture;
	int reader;
	void **registration;
	void (*exchange)(FILE **);
	FILE *pending[3];
};

static void
cancel_substitution(void *argument)
{
	struct substitution_streams *streams = argument;

	thread_stdout = streams->output;
	if (streams->exchange) {
		discard_pipeline_streams();
		if (streams->capture) {
			streams->exchange(streams->pending);
			discard_pipeline_streams();
		}
	}
	if (streams->capture) {
		ashell_unregister_owned_streams(streams->registration);
		/* Nobody will read buffered output after cancellation. */
		fpurge(streams->capture);
		fclose(streams->capture);
	}
	close(streams->reader);
}
#endif

/*
 * Execute a command inside back quotes.  If it's a builtin command, we
 * want to save its output in a block obtained from malloc.  Otherwise
 * we fork off a subprocess and get the output of the command via a pipe.
 * Should be called with interrupts off.
 */

void
evalbackcmd(union node *n, struct backcmd *result)
{
	int pip[2];
	struct job *jp;

	result->fd = -1;
	result->buf = NULL;
	result->nleft = 0;
	result->jp = NULL;
	if (n == NULL) {
		goto out;
	}

	if (pipe(pip) < 0)
		sh_error("Pipe call failed");
#if !TARGET_OS_IPHONE
	jp = makejob(n, 1);
	if (forkshell(jp, n, FORK_NOJOB) == 0) {
		FORCEINTON;
		close(pip[0]);
		if (pip[1] != 1) {
			dup2(pip[1], 1);
			close(pip[1]);
		}
		ifsfree();
		evaltreenr(n, EV_EXIT);
		/* NOTREACHED */
	}
	close(pip[1]);
#else
	jp = NULL;
	struct shparam saveparam = shellparam;
	struct parsefile *file_stop = parsefile;
	struct redirtab *redir_stop = pushredir(NULL);
	FILE *old_stdout = thread_stdout;
	FILE *capture = fdopen(pip[1], "w");
	void *registration = NULL;
	struct jmploc *savehandler = handler;
	struct jmploc jmploc;
	int raised;

	if (capture == NULL) {
		close(pip[0]);
		close(pip[1]);
		sh_error("Cannot open command substitution output");
	}
	if (ashell_register_owned_streams(thread_stdin, capture, thread_stderr, &registration)) {
		fclose(capture);
		close(pip[0]);
		sh_error("Cannot register command substitution output");
	}
	struct localvar_list *localvar_stop = pushlocalvars(0);
	pushdir();
	shellparam = copy_shell_params();
	/* In a pipeline such as "producer | case $(...) in ...", the
	 * pending endpoints belong to the selected command, not the capture. */
	void (*exchange)(FILE **) = dlsym(RTLD_DEFAULT, "ios_exchangeChildStreams");
	int cancelstate, direrr;
	struct substitution_streams streams = {
		old_stdout, capture, pip[0], &registration, exchange, {NULL, NULL, NULL}
	};
	if (exchange)
		exchange(streams.pending);
	pthread_cleanup_push(cancel_substitution, &streams);
	thread_stdout = capture;
	raised = setjmp(jmploc.loc);
	if (!raised) {
		handler = &jmploc;
		pushsubshellredir();
		pushsubshellvars();
		ifsfree();
		/* A short capture may be consumed without a subsequent job wait. */
		back_exitstatus = evaltree(n, 0);
	} else if (exception == EXEND) {
		/* exec ended the substitution, so its status and capture belong
		 * to the caller's expansion. Other exceptions still propagate. */
		back_exitstatus = exitstatus;
		raised = 0;
	}
	if (!raised)
		flushall();
	/* Unregister may wait for a borrower. Keep both pipe ends and
	 * the saved pipeline streams under cancellation cleanup until it returns. */
	ashell_unregister_owned_streams(&registration);
	/* Finish the stream handoff as one step. If a pending cancellation
	 * fires on re-enable, cleanup still owns the reader. */
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancelstate);
	thread_stdout = old_stdout;
	handler = savehandler;
	if (exchange) {
		discard_pipeline_streams();
		exchange(streams.pending);
	}
	fclose(capture);
	streams.capture = NULL;
	unwindredir(redir_stop);
	unwindfiles(file_stop);
	unwindlocalvars(localvar_stop);
	freeparam(&shellparam);
	shellparam = saveparam;
	direrr = popdir();
	pthread_setcancelstate(cancelstate, NULL);
	pthread_cleanup_pop(0);
	if (direrr) {
		close(pip[0]);
		sh_error("cannot restore command substitution directory");
	}
	if (raised) {
		close(pip[0]);
		longjmp(handler->loc, 1);
	}
#endif
	result->fd = pip[0];
	result->jp = jp;

out:
	TRACE(("evalbackcmd done: fd=%d buf=0x%x nleft=%d jp=0x%x\n",
		result->fd, result->buf, result->nleft, result->jp));
}

static struct strlist *fill_arglist(struct arglist *arglist,
				    union node **argpp)
{
	struct strlist **lastp = arglist->lastp;
	union node *argp;

	while ((argp = *argpp)) {
		expandarg(argp, arglist, EXP_FULL | EXP_TILDE);
		*argpp = argp->narg.next;
		if (*lastp)
			break;
	}

	return *lastp;
}

static int parse_command_args(struct arglist *arglist, union node **argpp,
			      const char **path)
{
	struct strlist *sp = arglist->list;
	char *cp, c;

	for (;;) {
		sp = unlikely(sp->next) ? sp->next :
					  fill_arglist(arglist, argpp);
		if (!sp)
			return 0;
		cp = sp->text;
		if (*cp++ != '-')
			break;
		if (!(c = *cp++))
			break;
		if (c == '-' && !*cp) {
			if (likely(!sp->next) && !fill_arglist(arglist, argpp))
				return 0;
			sp = sp->next;
			break;
		}
		do {
			switch (c) {
			case 'p':
				*path = defpath;
				break;
			default:
				/* run 'typecmd' for other options */
				return 0;
			}
		} while ((c = *cp++));
	}

	arglist->list = sp;
	return DO_NOFUNC;
}

/*
 * Execute a simple command.
 */

STATIC int
#ifdef notyet
evalcommand(union node *cmd, int flags, struct backcmd *backcmd)
#else
evalcommand(union node *cmd, int flags)
#endif
{
	struct localvar_list *localvar_stop;
	struct parsefile *file_stop;
	struct redirtab *redir_stop;
	union node *argp;
	struct arglist arglist;
	struct arglist varlist;
	char **argv;
	int argc;
	struct strlist *osp;
	struct strlist *sp;
#ifdef notyet
	int pip[2];
#endif
	struct cmdentry cmdentry;
	struct job *jp;
	char *lastarg;
	const char *path;
	int spclbltin;
	int cmd_flag;
	int execcmd;
	int redir_flags = REDIR_PUSH | REDIR_SAVEFD2;
	int status;
	char **nargv;
	int vflags;
	int vlocal;
#if TARGET_OS_IPHONE
	char* argv_0;
	int pipeline_exec;
	int report_missing = 0;
#endif

	errlinno = lineno = cmd->ncmd.linno;
	if (funcline)
		lineno -= funcline - 1;

	/* First expand the arguments. */
	TRACE(("evalcommand(0x%lx, %d) called\n", (long)cmd, flags));
	
	file_stop = parsefile;
	back_exitstatus = 0;

	cmdentry.cmdtype = CMDBUILTIN;
	cmdentry.u.cmd = &bltin;
	varlist.lastp = &varlist.list;
	*varlist.lastp = NULL;
	arglist.lastp = &arglist.list;
	*arglist.lastp = NULL;

	cmd_flag = 0;
	execcmd = 0;
	spclbltin = -1;
	vflags = 0;
	vlocal = 0;
	path = NULL;

	argc = 0;
	argp = cmd->ncmd.args;
	if ((osp = fill_arglist(&arglist, &argp))) {
		int pseudovarflag = 0;

		for (;;) {
			
			find_command(arglist.list->text, &cmdentry,
				     cmd_flag | DO_REGBLTIN, pathval());

			vlocal++;

			/* implement bltin and command here */
			if (cmdentry.cmdtype != CMDBUILTIN)
				break;

			pseudovarflag = cmdentry.u.cmd->flags & BUILTIN_ASSIGN;
			if (likely(spclbltin < 0)) {
				spclbltin =
					cmdentry.u.cmd->flags &
					BUILTIN_SPECIAL
				;
				vlocal = spclbltin ^ BUILTIN_SPECIAL;
			}
			execcmd = cmdentry.u.cmd == EXECCMD;
			if (likely(cmdentry.u.cmd != COMMANDCMD))
				break;

			cmd_flag = parse_command_args(&arglist, &argp, &path);
			if (!cmd_flag)
				break;
		}

		for (; argp; argp = argp->narg.next)
			expandarg(argp, &arglist,
				  pseudovarflag &&
				  isassignment(argp->narg.text) ?
				  EXP_VARTILDE : EXP_FULL | EXP_TILDE);

		for (sp = arglist.list; sp; sp = sp->next)
			argc++;

		if (execcmd && argc > 1)
			vflags = VEXPORT;
	}

#if TARGET_OS_IPHONE
	pipeline_exec = (flags & EV_PIPE_EXEC) && execcmd && argc > 1;
	if (pipeline_exec) {
		vlocal = 1;
		execcmd = 0;
	}
#endif
	localvar_stop = pushlocalvars(vlocal);

	/* Reserve one extra spot at the front for shellexec. */
	nargv = stalloc(sizeof (char *) * (argc + 2));
	argv = ++nargv;
	for (sp = arglist.list ; sp ; sp = sp->next) {
		TRACE(("evalcommand arg: %s\n", sp->text));
		
		*nargv++ = sp->text;
	}
	*nargv = NULL;

	lastarg = NULL;
	if (iflag && funcline == 0 && argc > 0)
		lastarg = nargv[-1];

	preverrout.fd = 2;
#if TARGET_OS_IPHONE
	preverrout.stream = thread_stdout;
	if (execcmd && argc == 1)
		redir_flags |= REDIR_EXEC_STDIN;
	/* Deferred commands skip socket_eval_input's persistent stdin wrapper. */
	if (pipeline_exec || ((flags & EV_NOFORK) && cmdentry.cmdtype != CMDBUILTIN))
		redir_flags |= REDIR_PIPE_EXEC;
	argv_0 = NULL;
#endif
	expredir(cmd->ncmd.redirect);
	redir_stop = pushredir(cmd->ncmd.redirect);
	status = redirectsafe(cmd->ncmd.redirect, redir_flags);

	if (unlikely(status)) {
bail:
		exitstatus = status;

#if TARGET_OS_IPHONE
		/* A redirection error ends this exec stage of the pipeline. */
		if (pipeline_exec || (execcmd && spclbltin > 0 && pipeline_job))
			exraise(EXEND);
#endif
		if (spclbltin > 0)
			exraise(EXERROR);

		goto out;
	}

	for (argp = cmd->ncmd.assign; argp; argp = argp->narg.next) {
		struct strlist **spp;

		spp = varlist.lastp;
		expandarg(argp, &varlist, EXP_VARTILDE);

		if (vlocal)
			mklocal((*spp)->text, VEXPORT);
		else
			setvareq((*spp)->text, vflags);
		
	}

	/* Print the command if xflag is set. */
	if (xflag) {
		struct output *out;
		int sep;

		out = &preverrout;
		outstr(expandstr(ps4val()), out);
		sep = 0;
		sep = eprintlist(out, varlist.list, sep);
		eprintlist(out, osp, sep);
		outcslow('\n', out);
#ifdef FLUSHERR
		flushout(out);
#endif
	}

	/* Now locate the command. */
	if (cmdentry.cmdtype != CMDBUILTIN ||
	    !(cmdentry.u.cmd->flags & BUILTIN_REGULAR)) {
		path = unlikely(path) ? path : pathval();
		find_command(argv[0], &cmdentry, cmd_flag | DO_ERR, path);

#if TARGET_OS_IPHONE
		// iOS addition to get command.wasm3 commands:
		if (cmdentry.cmdtype == CMDUNKNOWN) {
			char* newName = malloc(strlen(argv[0]) + strlen(".wasm3") + 1);
			sprintf(newName, "%s.wasm3", argv[0]);
			find_command(newName, &cmdentry, cmd_flag | DO_ERR, path);
			if (cmdentry.cmdtype == CMDNORMAL) {
				// I can't delete argv[0] yet (causes a crash)
				// but I need to delete newName.
				argv_0 = argv[0];
				argv[0] = newName;
			} else {
				free(newName);
				report_missing = 1;
			}
		}
		if (cmdentry.cmdtype == CMDERROR) 
			cmdentry.cmdtype = CMDUNKNOWN;
#endif
	}

	jp = NULL;

	/* Execute the command. */
	switch (cmdentry.cmdtype) {
	case CMDUNKNOWN:
#if TARGET_OS_IPHONE
		{
			FILE *borrowed_stdin = thread_stdin;
			FILE *borrowed_stdout = thread_stdout;
			FILE *borrowed_stderr = thread_stderr;
			FILE *input = NULL, *output = NULL, *error = NULL;

			/* No command will take these streams. A pending stderr
			 * duplicate can otherwise keep a backquote pipe open. */
			ios_activateChildStreams(&input, &output, &error);
			if (report_missing)
				sh_warnx("%s: %s", argv[0], errmsg(ENOENT, E_EXEC));
			restore_command_streams(input, output, error,
						borrowed_stdin, borrowed_stdout, borrowed_stderr);
		}
#endif
		status = 127;
#ifdef FLUSHERR
		flushout(&errout);
#endif
		goto bail;

	default:
#if TARGET_OS_IPHONE
		if (!(flags & EV_NOFORK)) {
			int interactiveStatusBefore = ios_storeInteractive(); 
			int stdinFlagsBefore = fcntl(fileno(thread_stdin), F_GETFL);
			char** localEnvironment = listvars(0,VUNSET,NULL);
			// Pass shell variables and command-prefix assignments.
			socket_exec_command(argv, localEnvironment);
			// store the result of executing the command:
			exitstatus = ios_getCommandStatus(); 
			// if the user started an interactive command (Vim), tell ios_system to handle key events again:
			if (interactiveStatusBefore)
				ios_startInteractive(); 
			else
				ios_stopInteractive(); 
			// Free the list allocated by listvars
			stunalloc(localEnvironment);
			// reset stdin to non-blocking:
			fcntl(fileno(thread_stdin), F_SETFL, stdinFlagsBefore);
			// set PWD to the proper value (but don't set OLDPWD)
			setpwd(NULL, 0);
			break;
		} else {
			if (local_stream_scopes) {
				int error = stage_deferred_exec_streams();
				if (error) {
					sh_warnx("cannot prepare pipeline streams: %s", strerror(error));
					status = 2;
					goto bail;
				}
			}
			char** localEnvironment = listvars(0,VUNSET,NULL);
			pipeline_exec_command(argv, localEnvironment);
			stunalloc(localEnvironment);
			break;
		}
		if (argv_0 != NULL) {
			// restore the old value of argv[0] so cleanup works:
			free(argv[0]);
			argv[0] = argv_0;
		}
#else 		
		/* Fork off a child process if necessary. */
		if (!(flags & EV_EXIT) || have_traps()) {
			INTOFF;
			jp = vforkexec(cmd, argv, path, cmdentry.u.index);
			break;
		}
		shellexec(argv, path, cmdentry.u.index);
		/* NOTREACHED */
#endif

	case CMDBUILTIN:
#if TARGET_OS_IPHONE
		if (pipeline_exec) {
			if (local_stream_scopes) {
				int error = stage_deferred_exec_streams();

				if (error) {
					sh_warnx("cannot prepare exec streams: %s", strerror(error));
					status = 2;
					goto bail;
				}
			}
			/* Let ios_system take the pending pipe before evaluating the
			 * producer. The enclosing pipeline owns the wait and status. */
			pipeline_exec_command(argv + 1, environment());
			exitstatus = 0;
			exraise(EXEND);
		}
#endif
		if (evalbltin(cmdentry.u.cmd, argc, argv, flags) &&
		    !(exception == EXERROR && spclbltin <= 0)) {
raise:
			longjmp(handler->loc, 1);
		}
		break;

	case CMDFUNCTION:
		if (evalfun(cmdentry.u.func, argc, argv, flags))
			goto raise;
		break;
	}

	status = waitforjob(jp);
	FORCEINTON;

out:
	if (cmd->ncmd.redirect)
		popredir(execcmd);
	unwindredir(redir_stop);
	unwindfiles(file_stop);
	unwindlocalvars(localvar_stop);
	if (lastarg)
		/* dsl: I think this is intended to be used to support
		 * '_' in 'vi' command mode during line editing...
		 * However I implemented that within libedit itself.
		 */
		setvar("_", lastarg, 0);

	return status;
}

#if TARGET_OS_IPHONE
static void
restore_command_streams(FILE *old_stdin, FILE *old_stdout, FILE *old_stderr,
		       FILE *borrowed_stdin, FILE *borrowed_stdout, FILE *borrowed_stderr)
{
	if (old_stdin != NULL) {
		int fd = fileno(thread_stdin);

		if ((fd < 0 || fd > 2) && thread_stdin != borrowed_stdin &&
		    thread_stdin != thread_stdout && thread_stdin != thread_stderr &&
		    thread_stdin != borrowed_stdout && thread_stdin != borrowed_stderr)
			fclose(thread_stdin);
		thread_stdin = old_stdin;
	}
	if (old_stderr != NULL) {
		if (thread_stderr != thread_stdout && thread_stderr != borrowed_stdin &&
		    thread_stderr != borrowed_stdout && thread_stderr != borrowed_stderr &&
		    fileno(thread_stderr) != fileno(old_stderr)) {
			fflush(thread_stderr);
			fclose(thread_stderr);
		}
		thread_stderr = old_stderr;
	}
	if (old_stdout != NULL) {
		fflush(thread_stdout);
		if (thread_stdout != borrowed_stdin && thread_stdout != borrowed_stdout &&
		    thread_stdout != borrowed_stderr && fileno(thread_stdout) != fileno(old_stdout))
			fclose(thread_stdout);
		thread_stdout = old_stdout;
	}
}
#endif

STATIC int
evalbltin(const struct builtincmd *cmd, int argc, char **argv, int flags)
{
	char *volatile savecmdname;
	struct jmploc *volatile savehandler;
	struct jmploc jmploc;
	int status;
	int i;
#if TARGET_OS_IPHONE
	FILE *volatile old_stdin = NULL;
	FILE *volatile old_stdout = NULL;
	FILE *volatile old_stderr = NULL;
	FILE *borrowed_stdin = thread_stdin;
	FILE *borrowed_stdout = thread_stdout;
	FILE *borrowed_stderr = thread_stderr;
#endif

	savecmdname = commandname;
	savehandler = handler;
	if ((i = setjmp(jmploc.loc)))
		goto cmddone;
	handler = &jmploc;
	commandname = argv[0];
	argptr = argv + 1;
	optptr = NULL;			/* initialize nextopt */
	// iOS, question: need to redirect output for EVALCMD, or only for builtin?
	// Normally, no: evalcmd calls evalstring which calls evaltree, so back to us.
	if (cmd == EVALCMD)
		status = evalcmd(argc, argv, flags);
	else {
#if TARGET_OS_IPHONE
		FILE *input = NULL, *output = NULL, *error = NULL;
		ios_activateChildStreams(&input, &output, &error);
		old_stdin = input;
		old_stdout = output;
		old_stderr = error;
#endif
		status = (*cmd->builtin)(argc, argv);
#if TARGET_OS_IPHONE
		/* Observe write errors while the builtin's stdout is still active. */
		if (fflush(thread_stdout) == EOF || ferror(thread_stdout)) {
			out1->flags |= OUTPUT_ERR;
			clearerr(thread_stdout);
		}
		restore_command_streams(old_stdin, old_stdout, old_stderr,
				borrowed_stdin, borrowed_stdout, borrowed_stderr);
		old_stdin = old_stdout = old_stderr = NULL;
#endif
	}
	flushall();
	if (outerr(out1))
		sh_warnx("%s: I/O error", commandname);
	status |= outerr(out1);
	exitstatus = status;
cmddone:
#if TARGET_OS_IPHONE
	if (i)
		restore_command_streams(old_stdin, old_stdout, old_stderr,
				borrowed_stdin, borrowed_stdout, borrowed_stderr);
#endif
	freestdout();
	commandname = savecmdname;
	handler = savehandler;

	return i;
}

STATIC int
evalfun(struct funcnode *func, int argc, char **argv, int flags)
{
	volatile struct shparam saveparam;
	struct jmploc *volatile savehandler;
	struct jmploc jmploc;
	int e;
	int savefuncline;
	int saveloopnest;

	saveparam = shellparam;
	savefuncline = funcline;
	saveloopnest = loopnest;
	savehandler = handler;
	if ((e = setjmp(jmploc.loc))) {
		goto funcdone;
	}
	INTOFF;
	handler = &jmploc;
	shellparam.malloc = 0;
	func->count++;
	funcline = func->n.ndefun.linno;
	loopnest = 0;
	INTON;
	shellparam.nparam = argc - 1;
	shellparam.p = argv + 1;
	shellparam.opt_ind = 1;
	shellparam.optoff = -1;
	evaltree(func->n.ndefun.body, flags & EV_CONTEXT);
funcdone:
	INTOFF;
	loopnest = saveloopnest;
	funcline = savefuncline;
	freefunc(func);
	freeparam(&shellparam);
	shellparam = saveparam;
	handler = savehandler;
	INTON;
	evalskip &= ~(SKIPFUNC | SKIPFUNCDEF);
	return e;
}


/*
 * Search for a command.  This is called before we fork so that the
 * location of the command will be available in the parent as well as
 * the child.  The check for "goodname" is an overly conservative
 * check that the name will not be subject to expansion.
 */

STATIC void
prehash(union node *n)
{
	struct cmdentry entry;

	if (n->type == NCMD && n->ncmd.args)
		if (goodname(n->ncmd.args->narg.text))
			find_command(n->ncmd.args->narg.text, &entry, 0,
				     pathval());
}



/*
 * Builtin commands.  Builtin commands whose functions are closely
 * tied to evaluation are implemented here.
 */

/*
 * No command given.
 */

STATIC int
bltincmd(int argc, char **argv)
{
	/*
	 * Preserve exitstatus of a previous possible redirection
	 * as POSIX mandates
	 */
	return back_exitstatus;
}


/*
 * Handle break and continue commands.  Break, continue, and return are
 * all handled by setting the evalskip flag.  The evaluation routines
 * above all check this flag, and if it is set they start skipping
 * commands rather than executing them.  The variable skipcount is
 * the number of loops to break/continue, or the number of function
 * levels to return.  (The latter is always 1.)  It should probably
 * be an error to break out of more loops than exist, but it isn't
 * in the standard shell so we don't make it one here.
 */

int
breakcmd(int argc, char **argv)
{
	int n = argc > 1 ? number(argv[1]) : 1;

	if (n <= 0)
		badnum(argv[1]);
	if (n > loopnest)
		n = loopnest;
	if (n > 0) {
		evalskip = (**argv == 'c')? SKIPCONT : SKIPBREAK;
		skipcount = n;
	}
	return 0;
}


/*
 * The return command.
 */

int
returncmd(int argc, char **argv)
{
	int skip;
	int status;

	/*
	 * If called outside a function, do what ksh does;
	 * skip the rest of the file.
	 */
	if (argv[1]) {
		skip = SKIPFUNC;
		status = number(argv[1]);
	} else {
		skip = SKIPFUNCDEF;
		status = exitstatus;
	}
	evalskip = skip;

	return status;
}


int
falsecmd(int argc, char **argv)
{
	return 1;
}


int
truecmd(int argc, char **argv)
{
	return 0;
}


int
execcmd(int argc, char **argv)
{
	if (argc > 1) {
#if TARGET_OS_IPHONE
		int interactiveStatusBefore = ios_storeInteractive();
		int status = socket_exec_command(argv + 1, environment());

		if (interactiveStatusBefore)
			ios_startInteractive();
		else
			ios_stopInteractive();
		/* End this shell with the status of the dispatched command. */
		exitstatus = status;
		exraise(EXEND);
#else
		iflag = 0;		/* exit on error */
		mflag = 0;
		optschanged();
		shellexec(argv + 1, pathval(), 0);
#endif
	}
	return 0;
}


STATIC int
eprintlist(struct output *out, struct strlist *sp, int sep)
{
	while (sp) {
		const char *p;

		p = " %s";
		p += (1 - sep);
		sep |= 1;
		outfmt(out, p, sp->text);
		sp = sp->next;
	}

	return sep;
}
