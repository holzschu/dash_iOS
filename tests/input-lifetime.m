// Verify borrowed command input and owned script cleanup through ios_system.
#import <Foundation/Foundation.h>
#import <ios_system/ios_system.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

static int (*shellMain)(int, char **);
int input_shell_main(int argc, char **argv) { return shellMain(argc, argv); }

static int descriptorCount(void) {
    int count = 0;
    for (int fd = 0; fd < getdtablesize(); ++fd)
        if (fcntl(fd, F_GETFD) >= 0) ++count;
    return count;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        BOOL redirMode = !strcmp(argv[2], "script-fd");
        FILE *unrelated = NULL;
        int hostFD = -1;
        if (redirMode) {
            unrelated = tmpfile();
            if (!unrelated || fputs("host\n", unrelated) < 0 || fflush(unrelated)) return 2;
            hostFD = fileno(unrelated);
            if (hostFD != 7) hostFD = fcntl(hostFD, F_DUPFD_CLOEXEC, 7);
            if (hostFD != 7) return 2;
        }
        alarm(5);
        void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!library || !(shellMain = dlsym(library, "main"))) return 2;
        BOOL scriptMode = redirMode || !strcmp(argv[2], "script");
        BOOL aliasMode = !strcmp(argv[2], "stdout-alias");
        BOOL stderrMode = !strcmp(argv[2], "stderr-dup");
        if (!scriptMode && !aliasMode && !stderrMode && strcmp(argv[2], "borrowed")) return 2;
        NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSString *script = @"read value; printf 'INPUT=%s\\n' \"$value\"";
        if (aliasMode) script = @"{ read value; printf 'INPUT=%s\\n' \"$value\" >&9; } 9>&1";
        if (stderrMode) script = @"read value; printf 'INPUT=%s\\n' \"$value\" >&2";
        if (redirMode) script =
            @"exec 7<&0 </dev/null\n"
             "if read -r value; then exit 3; fi\n"
             "{\n"
             "  {\n"
             "    read -r value <&7 && [ \"$value\" = nested ] || exit 4\n"
             "  } 7<<'NESTED'\n"
             "nested\n"
             "NESTED\n"
             "  if read -r value <&7; then exit 5; fi\n"
             "} 7</dev/null\n"
             "exec 8<&7\n"
             "read -r value <&8 && [ \"$value\" = first ] || exit 6\n"
             "exec <&7 7<&- 8<&-\n"
             "read -r value || exit 7\n"
             "read -r unused <&7\n"
             "[ \"$?\" -eq 2 ] || exit 8\n"
             "exec 8>/dev/null\n"
             "read -r unused <&8\n"
             "[ \"$?\" -eq 2 ] || exit 9\n"
             "exec 8>&-\n"
             "printf 'INPUT=%s\\n' \"$value\"\n";
        if (scriptMode && ![script writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:NULL]) return 2;
        initializeEnvironment();
        ios_switchSession("input-lifetime");
        FILE *input = tmpfile(), *output = tmpfile(), *error = tmpfile();
        void *registration = NULL;
        if (!input || !output || !error) return 2;
        fputs(redirMode ? "first\ncaller-input\n" : "caller-input\n", input);
        rewind(input);
        if (ashell_register_owned_streams(input, output, error, &registration)) return 2;
        ios_setStreams(input, output, error);
        replaceCommand(@"dash", @"input_shell_main", false);
        NSString *command = scriptMode ? [NSString stringWithFormat:@"dash '%@'", path] : [NSString stringWithFormat:@"dash -c '%@'", [script stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
        int before = descriptorCount();
        joinMainThread = false;
        pid_t root = ios_fork();
        ios_system(command.UTF8String);
        ios_waitpid(root);
        ashell_wait_owned_streams(registration);
        int status = ios_getCommandStatus();
        int after = descriptorCount();
        rewind(output);
        rewind(error);
        FILE *actualStream = stderrMode ? error : output;
        FILE *unusedStream = stderrMode ? output : error;
        char actual[64] = {0};
        size_t bytes = fread(actual, 1, sizeof actual - 1, actualStream);
        int diagnostic = fgetc(unusedStream);
        BOOL passed = status == 0 && bytes == 19 && !strcmp(actual, "INPUT=caller-input\n") &&
            (redirMode ? diagnostic != EOF : diagnostic == EOF) && before == after;
        rewind(input);
        passed = passed && fgetc(input) == (redirMode ? 'f' : 'c');
        BOOL hostPreserved = YES;
        if (redirMode) {
            char marker[5];
            hostPreserved = pread(hostFD, marker, sizeof marker, 0) == sizeof marker &&
                !memcmp(marker, "host\n", sizeof marker);
            passed = passed && hostPreserved;
            if (hostFD != fileno(unrelated)) close(hostFD);
            fclose(unrelated);
        }
        ashell_unregister_owned_streams(&registration);
        ios_setStreams(stdin, stdout, stderr);
        int inputClose = fclose(input), outputClose = fclose(output), errorClose = fclose(error);
        passed = passed && !inputClose && !outputClose && !errorClose;
        if (scriptMode) unlink(path.fileSystemRepresentation);
        dlclose(library);
        alarm(0);
        if (redirMode) dprintf(STDERR_FILENO, "host fd 7: %s\n", hostPreserved ? "preserved" : "changed");
        dprintf(STDERR_FILENO, "input %s: status=%d descriptors=%d/%d close=%d/%d/%d %s\n", argv[2], status, before, after, inputClose, outputClose, errorClose, passed ? "PASS" : "FAIL");
        return passed ? 0 : 1;
    }
}
