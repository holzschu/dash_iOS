// Exercise Dash's public entry with a-Shell's pipe and pane input modes.
#import <Foundation/Foundation.h>
#import <ios_system/ios_system.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

static int (*shellMain)(int, char **);

int prompt_dash_main(int argc, char **argv) {
    return shellMain(argc, argv);
}

static int count(const char *text, const char *marker) {
    int total = 0;
    while ((text = strstr(text, marker))) {
        total++;
        text += strlen(marker);
    }
    return total;
}

static BOOL typeAfterPrompt(int promptFD, int inputFD, char *out, size_t capacity, size_t *used,
                            const char *prompt, const char *line) {
    size_t start = *used;
    struct pollfd ready = { .fd = promptFD, .events = POLLIN };
    while (!strstr(out + start, prompt) && *used < capacity - 1) {
        if (poll(&ready, 1, 2000) != 1) return NO;
        ssize_t bytes = read(promptFD, out + *used, capacity - 1 - *used);
        if (bytes <= 0) return NO;
        *used += bytes;
    }
    return strstr(out + start, prompt) && write(inputFD, line, strlen(line)) == (ssize_t)strlen(line);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        BOOL pipeInput = !strcmp(argv[2], "pipe");
        BOOL socketInput = !strcmp(argv[2], "socket");
        BOOL ttyOutput = !strcmp(argv[2], "tty");
        BOOL ttyInput = ttyOutput || !strcmp(argv[2], "tty-redirect");
        if (!pipeInput && !socketInput && !ttyInput) return 2;

        alarm(8);
        int receipt = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 10);
        if (receipt < 0) return 2;

        void *image = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!image || !(shellMain = dlsym(image, "main"))) {
            fprintf(stderr, "Dash load failed: %s\n", dlerror());
            return 2;
        }
        int fd[2];
        if ((pipeInput && pipe(fd)) || (socketInput && socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) ||
            (ttyInput && openpty(&fd[1], &fd[0], NULL, NULL, NULL))) return 2;
        if (ttyInput) {
            struct termios mode;
            if (tcgetattr(fd[0], &mode)) return 2;
            mode.c_lflag &= ~ECHO;
            if (tcsetattr(fd[0], TCSANOW, &mode)) return 2;
        }
        BOOL promptsOnOutput = socketInput || ttyOutput;
        int promptPipe[2];
        if (!ttyOutput && pipe(promptPipe)) return 2;
        int promptFD = ttyOutput ? dup(fd[1]) : promptPipe[0];
        int promptWriter = ttyOutput ? dup(fd[0]) : promptPipe[1];
        if (promptFD < 0 || promptWriter < 0) return 2;

        FILE *input = fdopen(fd[0], "r");
        FILE *promptFile = fdopen(promptWriter, "w");
        FILE *otherFile = tmpfile();
        if (!input || !promptFile || !otherFile) return 2;
        FILE *output = promptsOnOutput ? promptFile : otherFile;
        FILE *error = promptsOnOutput ? otherFile : promptFile;
        setenv("TERM", "xterm", 1);
        setenv("ENV", "", 1);
        setenv("_DASH_LOGIN_SHELL", "1", 1);
        setenv("PS1", "PR1> ", 1);
        setenv("PS2", "PR2> ", 1);
        initializeEnvironment();
        ios_switchSession("prompt-probe");
        ios_setenv("ASHELL_IOS_SOCKET_INPUT", socketInput ? "1" : "0", 1);
        ios_setWindowSize(80, 24, "prompt-probe");
        ios_setStreams(input, output, error);
        ios_settty(input);
        ios_useNativeTTY(!pipeInput);
        void *registration = NULL;
        if (ashell_register_owned_streams(input, output, error, &registration)) return 2;
        replaceCommand(@"dash", @"prompt_dash_main", false);
        joinMainThread = false;
        pid_t root = ios_fork();
        if (ios_system("dash -i -E")) return 2;
        char out[1024] = {0}, err[1024] = {0};
        size_t used = 0;
        char *promptStream = promptsOnOutput ? out : err;
        const char *firstLine = ttyOutput ? "printf 'PROMPT_%s\\n' \\\r" : "printf 'PROMPT_%s\\n' \\\n";
        const char *secondLine = ttyOutput ? "RESULT\r" : "RESULT\n";
        if (!typeAfterPrompt(promptFD, fd[1], promptStream, sizeof(out), &used, "PR1> ", firstLine) ||
            !typeAfterPrompt(promptFD, fd[1], promptStream, sizeof(out), &used, "PR2> ", secondLine) ||
            !typeAfterPrompt(promptFD, fd[1], promptStream, sizeof(out), &used, "PR1> ", "exit\n")) {
            dprintf(receipt, "%s did not show the next prompt before input, captured <%s>\n", argv[2], promptStream);
            return 1;
        }
        if (ttyOutput) {
            /* Drain the PTY so libedit can restore its cooked mode. */
            struct pollfd ready = { .fd = promptFD, .events = POLLIN };
            while (used < sizeof(out) - 1 && poll(&ready, 1, 150) == 1) {
                ssize_t bytes = read(promptFD, out + used, sizeof(out) - 1 - used);
                if (bytes <= 0) break;
                used += bytes;
            }
        }
        ios_waitpid(root);
        int status = ios_getCommandStatus();
        ashell_wait_owned_streams(registration);
        ashell_unregister_owned_streams(&registration);
        ios_setStreams(stdin, stdout, stderr);

        char *otherStream = promptsOnOutput ? err : out;
        rewind(otherFile);
        fread(otherStream, 1, sizeof(out) - 1, otherFile);
        BOOL complete = feof(otherFile) && !ferror(otherFile);
        fclose(input);
        fclose(output);
        fclose(error);
        if (!ttyOutput) {
            ssize_t bytes = 0;
            while (used < sizeof(out) - 1 &&
                   (bytes = read(promptFD, promptStream + used, sizeof(out) - 1 - used)) > 0) {
                used += bytes;
            }
            complete = complete && bytes == 0;
        }
        close(promptFD);
        close(fd[1]);
        complete = complete && used < sizeof(out) - 1;
        int ps1 = count(promptStream, "PR1> ");
        int ps2 = count(promptStream, "PR2> ");
        const char *resultLine = ttyOutput ? "PROMPT_RESULT\r\n" : "PROMPT_RESULT\n";
        BOOL pass = complete && !status && ps1 == 2 && ps2 == 1 &&
            !count(otherStream, "PR1> ") && !count(otherStream, "PR2> ") &&
            count(out, "PROMPT_RESULT") == 1 && strstr(out, resultLine) &&
            !count(err, "PROMPT_RESULT") &&
            (promptsOnOutput || !strcmp(out, resultLine));
        dprintf(receipt, "%s: %s PS1=%d PS2=%d status=%d %s\n", argv[2],
                promptsOnOutput ? "stdout" : "stderr", ps1, ps2, status, pass ? "PASS" : "FAIL");
        if (!pass) dprintf(receipt, "stdout=<%s>\nstderr=<%s>\n", out, err);
        close(receipt);
        return !pass;
    }
}
