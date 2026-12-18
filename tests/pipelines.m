// Exercise the real Dash command entry with caller-owned streams.
#import <Foundation/Foundation.h>
#import <ios_system/ios_system.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <signal.h>
#include <sys/stat.h>
#include <limits.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>

static int openDescriptors(void) {
    int count=0;
    for(int fd=0;fd<256;fd++)if(fcntl(fd,F_GETFD)>=0)count++;
    return count;
}

static int (*shellMain)(int, char **);

// The embedding application owns this optional callback contract.
static int foregroundPID;
int ashell_pane_exchange_foreground_pid(int pid) {
    int previous = foregroundPID;
    foregroundPID = pid;
    return previous;
}

int pipeline_shell_main(int argc, char **argv) {
    return shellMain(argc, argv);
}

int pipeline_first_main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "closed")) {
        errno = 0;
        if (fgetc(thread_stdin) != EOF || errno != EBADF || !ferror(thread_stdin))
            return 8;
        fputs("closed", thread_stdout);
        return 7;
    }
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length = getline(&line, &capacity, thread_stdin);
    if (argc == 2 && !strcmp(argv[1], "eof") &&
        (fgetc(thread_stdin) != EOF || !feof(thread_stdin))) {
        free(line);
        return 8;
    }
    int status = length > 0 && fwrite(line, 1, length, thread_stdout) == (size_t)length ? 0 : 1;
    free(line);
    if (!status && argc == 2 && !strcmp(argv[1], "seven")) return 7;
    return status;
}

int pipeline_envprobe_main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "zero") || !strcmp(argv[1], "seven"))) {
        fputs("ok", thread_stdout);
        return !strcmp(argv[1], "seven") ? 7 : 0;
    }
    if (argc == 2 && !strcmp(argv[1], "valid")) {
        char **env = environmentVariables(ios_currentPid());
        for (; env && *env; env++) {
            const char *equals = strchr(*env, '=');
            if (!equals || equals == *env) return 7;
        }
        fprintf(thread_stdout, "valid\n");
        return 0;
    }
    const char *value = ios_getenv("FOO");
    fprintf(thread_stdout, "%s\n", value ? value : "missing");
    return 0;
}

// Stand-in for a-Shell's synchronous WebAssembly queue: each `wasm` command is stacked and
// blocks until the caller's wait runs the stack, producer first. The first argument
// picks the behaviour: emit writes a block, fail writes nothing, drain counts its input and
// skip ignores it. A skipping consumer runs before the producer, which then meets a closed pipe.
static struct {
    FILE *input, *output;
    dispatch_semaphore_t done;
    char kind;
} queued[2];
static int queuedCount;
static pthread_mutex_t queueLock = PTHREAD_MUTEX_INITIALIZER;
#define WASM_BYTES 4096

int pipeline_wasm_main(int argc, char **argv) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    pthread_mutex_lock(&queueLock);
    int slot = queuedCount++;
    queued[slot].input = thread_stdin;
    queued[slot].output = thread_stdout;
    queued[slot].done = done;
    queued[slot].kind = argc > 1 ? argv[1][0] : 0;
    pthread_mutex_unlock(&queueLock);
    finishedPreparingWebAssemblyCommand();
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return 0;
}

static void runQueued(int slot) {
    char block[WASM_BYTES];
    size_t total = 0, got;
    switch (queued[slot].kind) {
    case 'e':
        memset(block, 'x', sizeof(block));
        fwrite(block, 1, sizeof(block), queued[slot].output);
        fflush(queued[slot].output);
        break;
    case 'd':
        while ((got = fread(block, 1, sizeof(block), queued[slot].input)) > 0) total += got;
        fprintf(queued[slot].output, "%zu\n", total);
        fflush(queued[slot].output);
        break;
    }
    dispatch_semaphore_signal(queued[slot].done);
}

void executeWebAssemblyCommands(void) {
    if (queuedCount != 2) return;
    // Dash starts the consumer first, so find the producer by what it does.
    int producer = queued[0].kind == 'e' || queued[0].kind == 'f' ? 0 : 1;
    int consumer = 1 - producer;
    bool consumerSkips = queued[consumer].kind == 's';
    runQueued(consumerSkips ? consumer : producer);
    if (consumerSkips) usleep(200000);
    runQueued(consumerSkips ? producer : consumer);
    queuedCount = 0;
}

static void timedOut(int signal) {
    const char message[] = "pipeline regression timed out\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _Exit(124);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        signal(SIGALRM, timedOut);
        signal(SIGPIPE, SIG_IGN);
        alarm(5);
        void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!library || !(shellMain = dlsym(library, "main"))) {
            dprintf(STDERR_FILENO, "Cannot load Dash: %s\n", dlerror());
            return 2;
        }
        const char *script, *expected;
        char hereScript[640], hereExpected[544];
        int expectedStatus = 0;
        bool inputRedirectError = !strcmp(argv[2], "pipeline-error-input-redirect");
        bool subshellExec = !strcmp(argv[2], "subshell-exec-stdin");
        bool substitutionExec = !strcmp(argv[2], "substitution-exec-stdin");
        bool compoundExec = !strcmp(argv[2], "compound-exec-stdin");
        bool compoundDup = !strcmp(argv[2], "compound-dup-stdin");
        bool closedDup = !strcmp(argv[2], "compound-dup-closed");
        bool producerScope = !strcmp(argv[2], "pipeline-exec-producer-scope");
        bool execStageFile = !strcmp(argv[2], "pipeline-exec-stage-file");
        bool needsInputFiles = subshellExec || substitutionExec || compoundExec || compoundDup || producerScope || execStageFile;
        bool execGroupFile = !strcmp(argv[2], "pipeline-exec-group-file");
        bool execGroupHeredoc = !strcmp(argv[2], "pipeline-exec-group-heredoc");
        bool fileExec = execGroupFile || !strcmp(argv[2], "exec-stdin-file");
        bool pipeExec = !strcmp(argv[2], "exec-stdin-pipe");
        bool pipelineDup = !strcmp(argv[2], "pipeline-dup-stdin");
        bool subshellOutputExit = !strcmp(argv[2], "subshell-output-exit");
        bool subshellOutput = subshellOutputExit || !strcmp(argv[2], "subshell-output");
        bool substituteChild = !strcmp(argv[2], "substitute-child");
        bool substituteExit = !strcmp(argv[2], "substitute-exit");
        bool substituteError = !strcmp(argv[2], "substitute-error");
        bool directExecZero = !strcmp(argv[2], "direct-exec-zero");
        bool directExecSeven = !strcmp(argv[2], "direct-exec-seven");
        bool execProducerRedirect = !strcmp(argv[2], "pipeline-exec-producer-redirect");
        bool execStageParametersError = !strcmp(argv[2], "pipeline-exec-stage-parameters-error");
        bool execCompoundRedirect = !strcmp(argv[2], "pipeline-exec-compound-redirect");
        bool execCompoundMiddle = !strcmp(argv[2], "pipeline-exec-compound-middle-redirect");
        bool execCompoundFinal = !strcmp(argv[2], "pipeline-exec-compound-final-redirect");
        bool execConsumerStdin = !strcmp(argv[2], "pipeline-exec-consumer-stdin");
        bool execConsumerRedirect = !strcmp(argv[2], "pipeline-exec-consumer-redirect");
        bool execDirectRedirect = !strcmp(argv[2], "direct-exec-redirect");
        bool execMiddleRedirect = !strcmp(argv[2], "pipeline-exec-middle-redirect");
        bool execProducerMissing = !strcmp(argv[2], "pipeline-exec-producer-missing");
        bool execConsumerMissing = !strcmp(argv[2], "pipeline-exec-consumer-missing");
        bool emptyEval = !strcmp(argv[2], "pipeline-empty-eval");
        bool emptyEvalMiddle = !strcmp(argv[2], "pipeline-empty-eval-middle");
        bool execGroupOutput = !strcmp(argv[2], "pipeline-exec-group-output");
        bool execSubshell = !strcmp(argv[2], "pipeline-exec-subshell");
        bool substituteParameters = !strcmp(argv[2], "substitute-parameters");
        bool descriptorCase = substituteParameters || emptyEval || emptyEvalMiddle || needsInputFiles ||
            fileExec || pipeExec || closedDup || execDirectRedirect || pipelineDup || subshellOutput ||
            substituteChild || substituteExit || substituteError ||
            directExecZero || directExecSeven || !strncmp(argv[2], "pipeline-exec-", 14) ||
            !strcmp(argv[2], "closed-stdout");
        if (emptyEval) {
            script = "printf x | eval '' 2>&1";
            expected = "";
        } else if (emptyEvalMiddle) {
            script = "printf x | eval '' 2>&1 | first-line eof";
            expected = "";
            expectedStatus = 1;
        } else if (!strcmp(argv[2], "pipeline-exec-prefix")) {
            script = "FOO=outer; FOO=inner exec envprobe | first-line; printf '%s:%s:tail\\n' \"$?\" \"$FOO\"";
            expected = "inner\n0:outer:tail\n";
        } else if (execGroupOutput) {
            script = "printf x | { exec first-line seven; printf unreachable; } >\"$PATH/exec-output\"; "
                     "rc=$?; printf 'tail:%s\\n' \"$rc\"; exit \"$rc\"";
            expected = "tail:7\n";
            expectedStatus = 7;
        } else if (execGroupFile || execGroupHeredoc) {
            script = execGroupFile ? ": | { first-line; exec first-line seven; } <\"$PATH/two-lines\"" :
                                     ": | { first-line; exec first-line seven; } <<EOF\none\ntwo\nEOF";
            expected = "one\ntwo\n";
            expectedStatus = 7;
        } else if (execSubshell) {
            script = "printf x | (exec first-line seven; printf unreachable); "
                     "rc=$?; printf ':tail:%s\\n' \"$rc\"; exit \"$rc\"";
            expected = "x:tail:7\n";
            expectedStatus = 7;
        } else if (substituteParameters) {
            script = "set -- first second; value=$(shift; printf '%s' \"$1\"; set -- inner); "
                     "printf '%s:%s:%s\\n' \"$value\" \"$1\" \"$2\"";
            expected = "second:first:second\n";
        } else if (producerScope) {
            script = "FOO=outer; before=$(pwd -P); exec 7<\"$PATH/outer\" || exit 3; "
                     "{ FOO=inner; cd \"$PATH\" && [ -f first-line ] || exit 4; "
                     "exec 7<\"$PATH/inner\"; read -r line <&7 && printf '%s:%s\\n' \"$FOO\" \"$line\"; } | first-line || exit 5; "
                     "[ \"$(pwd -P)\" = \"$before\" ] || exit 6; read -r line <&7 && printf '%s:%s:tail\\n' \"$FOO\" \"$line\"";
            expected = "inner:inner\nouter:outer:tail\n";
        } else if (execProducerRedirect) {
            script = "exec first-line <\"$PATH/missing-redirect\" | first-line; printf '%s:tail\\n' \"$?\"";
            expected = "1:tail\n";
        } else if (execCompoundRedirect) {
            script = "{ exec first-line <\"$PATH/missing-redirect\"; printf unreachable; } | first-line; "
                     "printf '%s:tail\\n' \"$?\"";
            expected = "1:tail\n";
        } else if (execCompoundMiddle) {
            script = "set -e; printf x | { exec first-line <\"$PATH/missing-redirect\"; printf unreachable; } "
                     "| envprobe zero; printf ':%s:tail' \"$?\"";
            expected = "ok:0:tail";
        } else if (execCompoundFinal) {
            script = "printf x | { exec first-line <\"$PATH/missing-redirect\"; printf unreachable; }; "
                     "printf '%s:tail\\n' \"$?\"";
            expected = "2:tail\n";
        } else if (!strcmp(argv[2], "pipeline-exec-closed-stdin")) {
            script = "printf x | { exec 0<&-; exec envprobe seven; }";
            expected = "ok";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "pipeline-exec-closed-stdin-read")) {
            script = "printf x | { exec 0<&-; exec first-line closed; printf unreachable; }; "
                     "[ \"$?\" -eq 7 ] || exit 9; "
                     "printf x | { exec 0<&-; exec first-line closed; }";
            expected = "closedclosed";
            expectedStatus = 7;
        } else if (execStageFile) {
            script = "exec <\"$PATH/outer\"; "
                     "printf 'pipe\\n' | { exec first-line; } || exit 3; "
                     "printf 'pipe\\n' | exec first-line || exit 4; "
                     "printf 'pipe\\n' | { exec <\"$PATH/inner\"; exec first-line; } || exit 5; "
                     "printf 'pipe\\n' | { exec <\"$PATH/inner\"; first-line; } || exit 6; "
                     "printf 'pipe\\n' | { exec <\"$PATH/inner\"; first-line <\"$PATH/outer\"; } || exit 7; "
                     "first-line";
            expected = "pipe\npipe\ninner\ninner\nouter\nouter\n";
        } else if (execConsumerStdin) {
            script = "printf x | exec </dev/null; status=$?; "
                     "read -r line && printf '%s:%s:tail\\n' \"$status\" \"$line\"";
            expected = "0:caller input:tail\n";
        } else if (!strcmp(argv[2], "pipeline-exec-closed-error")) {
            script = "{ printf 'pipe\\n' | first-line; } 2>&-";
            expected = "pipe\n";
        } else if (!strcmp(argv[2], "pipeline-exec-reader-closed-error")) {
            script = "printf 'pipe\\n' | { :; first-line seven 2>&-; }";
            expected = "pipe\n";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "pipeline-exec-reader-after-builtin")) {
            script = "printf 'pipe\\n' | { :; first-line seven; }";
            expected = "pipe\n";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "pipeline-exec-after-builtin")) {
            script = "printf 'pipe\\n' | { :; exec first-line seven; }";
            expected = "pipe\n";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "pipeline-exec-compound-reader")) {
            script = "printf x | { exec first-line seven; printf unreachable; }; printf ':%s:tail\\n' \"$?\"";
            expected = "x:7:tail\n";
        } else if (!strcmp(argv[2], "pipeline-exec-stage-parameters")) {
            script = "set -- caller second; { shift; printf '%s:' \"$1\"; set -- stage; printf '%s' \"$1\"; } "
                     "| first-line; printf ':%s:%s:%s\\n' \"$?\" \"$1\" \"$2\"";
            expected = "second:stage:0:caller:second\n";
        } else if (execStageParametersError) {
            script = "set -- caller second; { shift; set -- stage; exec first-line <\"$PATH/missing-redirect\"; "
                     "printf unreachable; } | first-line; printf '%s:%s:%s\\n' \"$?\" \"$1\" \"$2\"";
            expected = "1:caller:second\n";
        } else if (execConsumerRedirect) {
            script = "printf x | exec first-line 7<&0 <\"$PATH/missing-redirect\"; printf '%s:tail\\n' \"$?\"; "
                     "if { read -r line <&7; } 2>/dev/null; then exit 4; else [ \"$?\" -eq 2 ]; fi";
            expected = "2:tail\n";
        } else if (execMiddleRedirect) {
            script = "set -e; printf x | exec first-line <\"$PATH/missing-redirect\" | envprobe zero; printf ':%s:tail' \"$?\"";
            expected = "ok:0:tail";
        } else if (execDirectRedirect) {
            script = "exec first-line <\"$PATH/missing-redirect\"; printf unreachable";
            expected = "";
            expectedStatus = 2;
        } else if (execProducerMissing) {
            script = "exec absent-exec-505 | first-line; printf '%s:tail\\n' \"$?\"";
            expected = "1:tail\n";
        } else if (execConsumerMissing) {
            script = "printf x | exec absent-exec-505; printf '%s:tail\\n' \"$?\"";
            expected = "127:tail\n";
        } else if (!strcmp(argv[2], "pipeline-exec-producer")) {
            script = "exec envprobe zero | first-line; printf ':%s:tail' \"$?\"";
            expected = "ok:0:tail";
        } else if (!strcmp(argv[2], "pipeline-exec-substitution")) {
            script = "value=$(exec envprobe zero | first-line; printf tail); printf '<%s>:%s\\n' \"$value\" \"$?\"";
            expected = "<oktail>:0\n";
        } else if (!strcmp(argv[2], "pipeline-exec-producer-seven")) {
            script = "(exec envprobe seven; printf unreachable) | first-line; printf ':%s:tail' \"$?\"";
            expected = "ok:0:tail";
        } else if (!strcmp(argv[2], "pipeline-exec-last-zero")) {
            script = "set -e; FOO=outer; false && :; printf 'pipe\\n' | FOO=inner exec first-line 3<&0 <&3; "
                     "printf '%s:%s:tail\\n' \"$?\" \"$FOO\"; "
                     "if { read -r line <&3; } 2>/dev/null; then exit 4; else [ \"$?\" -eq 2 ]; fi";
            expected = "pipe\n0:outer:tail\n";
        } else if (!strcmp(argv[2], "pipeline-exec-last-seven")) {
            script = "value=$(printf 'pipe\\n' | exec first-line seven); printf '<%s>:%s\\n' \"$value\" \"$?\"";
            expected = "<pipe>:7\n";
        } else if (!strcmp(argv[2], "pipeline-exec-compound-errexit")) {
            script = "set -e; printf ran >\"$PATH/producer\" | { false; printf survived; }";
            expected = "";
            expectedStatus = 1;
        } else if (!strcmp(argv[2], "substitute-bindings")) {
            script = "value=outer; captured=$(value=inner; printf %s \"$value\"); printf %s:%s \"$value\" \"$captured\"";
            expected = "outer:inner";
        } else if (!strcmp(argv[2], "pipeline-exec-errexit")) {
            script = "set -e; printf 'pipe\\n' | exec first-line seven; printf unreachable";
            expected = "pipe\n";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "pipeline-exec-middle")) {
            script = "printf 'pipe\\n' | exec first-line | first-line; printf '%s:tail\\n' \"$?\"";
            expected = "pipe\n0:tail\n";
        } else if (directExecZero || directExecSeven) {
            script = directExecSeven ? "exec envprobe seven; printf unreachable" : "exec envprobe zero; printf unreachable";
            expected = "ok";
            expectedStatus = directExecSeven ? 7 : 0;
        } else if (substituteChild || substituteExit) {
            script = substituteExit ?
                "value=$(eval 'exec envprobe seven; printf unreachable')\nprintf '<%s>:%s\\n' \"$value\" \"$?\"" :
                "value=$(exec envprobe zero; printf unreachable); printf '<%s>:%s\\n' \"$value\" \"$?\"";
            expected = substituteExit ? "<ok>:7\n" : "<ok>:0\n";
        } else if (substituteError) {
            script = "value=$(export 1bad=value)\nprintf unreachable";
            expected = "";
            expectedStatus = 2;
        } else if (pipelineDup) {
            script = "printf 'pipe\\n' | first-line 3<&0 <&3 || exit 3; "
                     "read -r line && printf '%s\\n' \"$line\"";
            expected = "pipe\ncaller input\n";
        } else if (subshellOutput) {
            script = subshellOutputExit ?
                "(printf one; printf two; exit 7) >\"$PATH/subshell-output\"; "
                "[ \"$?\" -eq 7 ] || exit 4; printf 'caller\\n'" :
                "(printf one; printf two) >\"$PATH/subshell-output\" || exit 3; printf 'caller\\n'";
            expected = "caller\n";
        } else if (compoundDup) {
            script = "exec <\"$PATH/outer\" || exit 3; "
                     "{ read -r line <&3 && printf '%s\\n' \"$line\"; } 3<&0 || exit 4; "
                     "{ read -r line <&3 && printf '%s\\n' \"$line\"; } <\"$PATH/inner\" 3<&0";
            expected = "outer\ninner\n";
        } else if (closedDup) {
            script = "{ : 3>&1; } >&-";
            expected = "";
            expectedStatus = 2;
        } else if (fileExec) {
            script = "exec <\"$PATH/two-lines\" || exit 3; first-line || exit 4; first-line";
            expected = "one\ntwo\n";
        } else if (pipeExec) {
            script = "exec <<'INPUT'\none\ntwo\nINPUT\nfirst-line || exit 4; first-line";
            expected = "one\ntwo\n";
        } else if (subshellExec) {
            script = "exec <\"$PATH/outer\" || exit 3; "
                     "(exec <\"$PATH/inner\" || exit 4; read -r line && printf '%s\\n' \"$line\") || exit 5; "
                     "read -r line && printf '%s\\n' \"$line\"";
            expected = "inner\nouter\n";
        } else if (substitutionExec) {
            script = "exec <\"$PATH/outer\" || exit 3; "
                     "captured=$(exec <\"$PATH/inner\" && read -r line && printf %s \"$line\") || exit 4; "
                     "printf '%s\\n' \"$captured\"; read -r line && printf '%s\\n' \"$line\" || exit 5\n"
                     "exec <\"$PATH/outer\" 7<<EOF 8<&0\n"
                     "$(exec <\"$PATH/inner\"; printf heredoc)\n"
                     "EOF\n"
                     "read -r line <&8 && printf '%s\\n' \"$line\"";
            expected = "inner\nouter\nouter\n";
        } else if (compoundExec) {
            script = "{ exec <\"$PATH/inner\" && read -r line && printf '%s\\n' \"$line\"; } <\"$PATH/outer\" || exit 3; "
                     "read -r line && printf '%s\\n' \"$line\"";
            expected = "inner\ncaller input\n";
        } else if (!strcmp(argv[2], "closed-stdout")) {
            script = "printf hidden >&-; printf 'status=%s\\n' \"$?\"; printf 'visible\\n'";
            expected = "status=1\nvisible\n";
        } else if (!strcmp(argv[2], "group")) {
            script = "{ printf 'one\\n'; printf 'two\\n'; } | first-line";
            expected = "one\n";
        } else if (!strcmp(argv[2], "compound-stdin")) {
            script = "exec </dev/null; { read -r line && printf '%s\\n' \"$line\"; } <<EOF\n"
                     "local\nEOF\nif read -r line; then exit 8; fi";
            expected = "local\n";
        } else if (!strcmp(argv[2], "nested-case")) {
            // Autoconf builds its variable cache with a case between two
            // pipes. Its selector inspects a subshell's combined output.
            script = "(printf 'value\\n') 2>&1 | "
                     "case \"$( (printf select) 2>&1 )\" in select) first-line eof ;; esac | first-line eof";
            expected = "value\n";
        } else if (!strcmp(argv[2], "early-reader")) {
            script = "{ while :; do printf 'x\\n'; done; } | first-line";
            expected = "x\n";
        } else if (!strcmp(argv[2], "heredoc")) {
            script = "first-line <<EOF | first-line\none\ntwo\nEOF\n";
            expected = "one\n";
        } else if (!strcmp(argv[2], "heredoc-512") || !strcmp(argv[2], "heredoc-513")) {
            int width = !strcmp(argv[2], "heredoc-512") ? 511 : 512;
            snprintf(hereScript, sizeof hereScript,
                     "first-line <<EOF\n%0*d\nEOF\nfirst-line <<EOF\nnext\nEOF\n", width, 1);
            snprintf(hereExpected, sizeof hereExpected, "%0*d\nnext\n", width, 1);
            script = hereScript;
            expected = hereExpected;
        } else if (!strcmp(argv[2], "subshell-next")) {
            script = "(exit 7); printf 'next\\n'";
            expected = "next\n";
        } else if (!strcmp(argv[2], "subshell-status")) {
            script = "(exit 7)";
            expected = "";
            expectedStatus = 7;
        } else if (!strcmp(argv[2], "wasm-producer-eof")) {
            script = "wasm emit | wasm drain";
            expected = "4096\n";
        } else if (!strcmp(argv[2], "wasm-producer-fails")) {
            script = "wasm fail | wasm drain; printf 'next\\n'";
            expected = "0\nnext\n";
        } else if (!strcmp(argv[2], "wasm-consumer-skips")) {
            script = "wasm emit | wasm skip; printf 'next\\n'";
            expected = "next\n";
        } else if (!strcmp(argv[2], "unset-semantics")) {
            script = "export FOO=outer; unset FOO; envprobe; printf x | envprobe; exec envprobe";
            expected = "missing\nmissing\nmissing\n";
        } else if (!strcmp(argv[2], "unset-environment")) {
            script = "unset ASHELL_ABSENT; envprobe valid; printf x | envprobe valid; exec envprobe valid";
            expected = "valid\nvalid\nvalid\n";
        } else if (!strcmp(argv[2], "pipeline-environment")) {
            script = "FOO=private; envprobe; printf x | envprobe; export FOO=outer; envprobe; FOO=inner envprobe; envprobe; printf x | envprobe; printf x | FOO=pipe envprobe; envprobe";
            expected = "private\nprivate\nouter\ninner\nouter\nouter\npipe\nouter\n";
        } else if (!strcmp(argv[2], "command-consumer")) {
            script = "printf 'x\\n' | command first-line"; expected = "x\n";
        } else if (inputRedirectError) {
            // A shell identifier lets the external producer's pipe stay pending for ios_system.
            script = "envprobe <\"$PATH/missing-input\" | first-line >>\"$PATH/append-output\"; "
                     "printf '%s\\n' \"$?\"; printf 'continued\\n' | first-line; first-line";
            expected = "1\ncontinued\ncaller input\n";
        } else if (!strcmp(argv[2], "pipeline-error-middle")) {
            script = "envprobe | absent-consumer-1280 | first-line; printf '%s\\n' \"$?\"";
            expected = "1\n"; // first-line saw EOF
        } else if (!strcmp(argv[2], "pipeline-error-missing")) {
            script = "envprobe | absent-consumer-1280; printf '%s\\n' \"$?\"; printf 'ok\\n' | first-line";
            expected = "127\nok\n";
        } else if (!strcmp(argv[2], "pipeline-error-both")) {
            script = "export 1bad=value | absent-consumer-1280";
            expected = "";
            expectedStatus = 127;
        } else if (!strcmp(argv[2], "pipeline-error-next")) {
            // Preserve the dash_iOS baseline list abort deliberately.
            script = "export 1bad=value | first-line; printf 'next\\n'";
            expected = "";
            expectedStatus = 1;
        } else if (!strcmp(argv[2], "pipeline-error-unwind")) {
            script = "export 1bad=value | first-line";
            expected = "";
            expectedStatus = 1;
        } else return 2;
        initializeEnvironment();
        ios_switchSession("pipeline-regression");
        // Dash resolves external commands through PATH before ios_system dispatch.
        char markerDirectory[PATH_MAX];
        snprintf(markerDirectory, sizeof(markerDirectory), "%spipeline-markers.XXXXXX", NSTemporaryDirectory().fileSystemRepresentation);
        if (!mkdtemp(markerDirectory)) return 2;
        char markerPath[PATH_MAX];
        snprintf(markerPath, sizeof(markerPath), "%s/first-line", markerDirectory);
        FILE *marker = fopen(markerPath, "w");
        if (!marker || fclose(marker) || chmod(markerPath, 0755)) return 2;
        snprintf(markerPath, sizeof(markerPath), "%s/wasm", markerDirectory);
        marker = fopen(markerPath, "w");
        if (!marker || fclose(marker) || chmod(markerPath, 0755)) return 2;
        snprintf(markerPath, sizeof(markerPath), "%s/envprobe", markerDirectory);
        marker = fopen(markerPath, "w");
        if (!marker || fclose(marker) || chmod(markerPath, 0755)) return 2;
        char outerPath[PATH_MAX], innerPath[PATH_MAX];
        if (needsInputFiles) {
            snprintf(outerPath, sizeof outerPath, "%s/outer", markerDirectory);
            snprintf(innerPath, sizeof innerPath, "%s/inner", markerDirectory);
            FILE *outer = fopen(outerPath, "w"), *inner = fopen(innerPath, "w");
            if (!outer || !inner || fputs("outer\n", outer) == EOF ||
                fputs("inner\n", inner) == EOF || fclose(outer) || fclose(inner)) return 2;
        }
        char twoLinesPath[PATH_MAX];
        if (fileExec) {
            snprintf(twoLinesPath, sizeof twoLinesPath, "%s/two-lines", markerDirectory);
            FILE *lines = fopen(twoLinesPath, "w");
            if (!lines || fputs("one\ntwo\n", lines) == EOF || fclose(lines)) return 2;
        }
        ios_setenv("PATH", markerDirectory, 1);
        FILE *input = tmpfile(), *output = tmpfile(), *error = tmpfile();
        if (!input || !output || !error) return 2;
        if (inputRedirectError || compoundExec || compoundDup || pipelineDup || execConsumerStdin) {
            if (fputs("caller input\n", input) == EOF) return 2;
            rewind(input);
        }
        void *registration = NULL;
        if (ashell_register_owned_streams(input, output, error, &registration)) return 2;
        ios_setStreams(input, output, error);
        replaceCommand(@"dash", @"pipeline_shell_main", false);
        replaceCommand(@"first-line", @"pipeline_first_main", false);
        replaceCommand(@"wasm", @"pipeline_wasm_main", false);
        replaceCommand(@"envprobe", @"pipeline_envprobe_main", false);
        // Quote embedded apostrophes for the outer ios_system command parser.
        NSString *quoted = [[NSString stringWithUTF8String:script] stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"];
        NSString *command = [NSString stringWithFormat:@"dash -c '%@'", quoted];
        joinMainThread = false;
        int descriptorsBefore = openDescriptors();
        pid_t root = ios_fork();
        ios_system(command.UTF8String);
        ios_waitpid(root);
        ashell_wait_owned_streams(registration);
        int status = ios_getCommandStatus();
        int descriptorsAfter = openDescriptors();
        ashell_unregister_owned_streams(&registration);
        rewind(output);
        char actual[sizeof hereExpected] = {0};
        size_t length = fread(actual, 1, sizeof(actual) - 1, output);
        BOOL passed = length == strlen(expected) && !strcmp(actual, expected) && status == expectedStatus && foregroundPID == 0;
        if (!strcmp(argv[2], "pipeline-exec-compound-errexit")) {
            NSString *path = [[NSString stringWithUTF8String:markerDirectory] stringByAppendingPathComponent:@"producer"];
            NSData *contents = [NSData dataWithContentsOfFile:path];
            passed = passed && [contents isEqualToData:[@"ran" dataUsingEncoding:NSUTF8StringEncoding]];
            if (unlink(path.fileSystemRepresentation)) passed = NO;
        }
        if (descriptorCase) {
            dprintf(STDERR_FILENO, "Descriptor regression output: [%s], descriptors=%d/%d\n",
                    actual, descriptorsBefore, descriptorsAfter);
            passed = passed && descriptorsBefore == descriptorsAfter;
        }
        if (!strcmp(argv[2], "command-consumer") || !strncmp(argv[2], "pipeline-error-", 15)) {
            dprintf(2,"pipeline descriptors before=%d after=%d %s\n",descriptorsBefore,descriptorsAfter,descriptorsBefore==descriptorsAfter?"PASS":"FAIL");
            passed=passed&&descriptorsBefore==descriptorsAfter;
        }
        if (execGroupOutput) {
            NSString *path = [[NSString stringWithUTF8String:markerDirectory] stringByAppendingPathComponent:@"exec-output"];
            NSData *contents = [NSData dataWithContentsOfFile:path];
            const char expectedFile[] = "x";
            passed = passed && [contents isEqualToData:[NSData dataWithBytes:expectedFile length:sizeof expectedFile - 1]];
            if (unlink(path.fileSystemRepresentation)) passed = NO;
        }
        if (execGroupOutput || execGroupFile || execGroupHeredoc || execSubshell || substituteParameters) {
            rewind(error);
            passed = passed && fgetc(error) == EOF && feof(error);
        }
        if (subshellOutput) {
            NSString *path = [[NSString stringWithUTF8String:markerDirectory] stringByAppendingPathComponent:@"subshell-output"];
            NSData *contents = [NSData dataWithContentsOfFile:path];
            const char expectedFile[] = "onetwo";
            BOOL exact = [contents isEqualToData:[NSData dataWithBytes:expectedFile length:sizeof expectedFile - 1]];
            dprintf(STDERR_FILENO, "Subshell file: [%.*s]\n", (int)contents.length,
                    contents.length ? (const char *)contents.bytes : "");
            passed = passed && exact;
            if (unlink(path.fileSystemRepresentation)) passed = NO;
        }
        if (substituteChild || substituteExit || substituteError) {
            rewind(error);
            char diagnostic[512] = {0};
            size_t diagnosticLength = fread(diagnostic, 1, sizeof diagnostic - 1, error);
            if (diagnosticLength)
                dprintf(STDERR_FILENO, "Exec substitution diagnostic: [%s]\n", diagnostic);
            passed = passed && (substituteError ? strstr(diagnostic, "1bad") != NULL : diagnosticLength == 0);
        }
        if (execProducerRedirect || execConsumerRedirect || execMiddleRedirect || execDirectRedirect ||
            execCompoundRedirect || execCompoundMiddle || execCompoundFinal || execStageParametersError || execProducerMissing || execConsumerMissing) {
            rewind(error);
            char diagnostic[PATH_MAX + 128] = {0};
            fread(diagnostic, 1, sizeof diagnostic - 1, error);
            dprintf(STDERR_FILENO, "Exec diagnostic: [%s]\n", diagnostic);
            passed = passed && ((execProducerMissing || execConsumerMissing) ?
                strstr(diagnostic, "absent-exec-505: command not found") != NULL :
                strstr(diagnostic, "cannot open ") && strstr(diagnostic, "/missing-redirect:"));
        }
        if (closedDup) {
            rewind(error);
            char diagnostic[512] = {0};
            fread(diagnostic, 1, sizeof diagnostic - 1, error);
            dprintf(STDERR_FILENO, "Closed descriptor diagnostic: [%s]\n", diagnostic);
            passed = passed && strstr(diagnostic, "Bad file descriptor");
        }
        if (!strcmp(argv[2], "pipeline-error-missing")) {
            rewind(error);
            char diagnostic[512] = {0};
            fread(diagnostic, 1, sizeof(diagnostic) - 1, error);
            passed = passed && strstr(diagnostic, "absent-consumer-1280: not found");
        }
        if (inputRedirectError) {
            rewind(error);
            char diagnostic[PATH_MAX + 128] = {0};
            fread(diagnostic, 1, sizeof(diagnostic) - 1, error);
            passed = passed && strstr(diagnostic, "cannot open ") && strstr(diagnostic, "/missing-input:");

            char appendPath[PATH_MAX];
            snprintf(appendPath, sizeof(appendPath), "%s/append-output", markerDirectory);
            FILE *append = fopen(appendPath, "r");
            BOOL empty = append && fgetc(append) == EOF && feof(append);
            if (append && fclose(append)) empty = NO;
            if (unlink(appendPath)) empty = NO;
            passed = passed && empty;
        }
        ios_setStreams(stdin, stdout, stderr);
        if (fclose(input) || fclose(output) || fclose(error)) return 1;
        alarm(0);
        dprintf(STDERR_FILENO, "Dash %s: status=%d bytes=%zu %s\n", argv[2], status, length, passed ? "PASS" : "FAIL");
        if (!strncmp(argv[2], "pipeline-error-", 15))
            dprintf(STDERR_FILENO, "Foreground idle after pipeline error: %s\n", foregroundPID == 0 ? "PASS" : "FAIL");
        dlclose(library);
        unlink(markerPath);
        snprintf(markerPath, sizeof(markerPath), "%s/wasm", markerDirectory);
        unlink(markerPath);
        snprintf(markerPath, sizeof(markerPath), "%s/first-line", markerDirectory);
        unlink(markerPath);
        if (needsInputFiles) {
            unlink(outerPath);
            unlink(innerPath);
        }
        if (fileExec) unlink(twoLinesPath);
        rmdir(markerDirectory);
        return passed ? 0 : 1;
    }
}
