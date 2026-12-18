// Verify borrowed command input and owned script cleanup through ios_system.
#import <Foundation/Foundation.h>
#import <ios_system/ios_system.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

static int (*shellMain)(int, char **);
int input_shell_main(int argc, char **argv) { return shellMain(argc, argv); }

int input_first_line_main(int argc, char **argv) {
    char line[64];
    return !fgets(line, sizeof line, thread_stdin) || fputs(line, thread_stdout) == EOF;
}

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
        BOOL groupMode = !strcmp(argv[2], "compound-redir");
        BOOL heredocMode = !strcmp(argv[2], "compound-heredoc-substitution");
        BOOL scriptMode = redirMode || groupMode || heredocMode || !strcmp(argv[2], "script");
        BOOL aliasMode = !strcmp(argv[2], "stdout-alias");
        BOOL stderrMode = !strcmp(argv[2], "stderr-dup");
        BOOL missingMode = !strcmp(argv[2], "missing-redir");
        if (!scriptMode && !aliasMode && !stderrMode && !missingMode && strcmp(argv[2], "borrowed")) return 2;
        NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSString *script = @"read value; printf 'INPUT=%s\\n' \"$value\"";
        if (aliasMode) script = @"{ read value; printf 'INPUT=%s\\n' \"$value\" >&9; } 9>&1";
        if (stderrMode) script = @"read value; printf 'INPUT=%s\\n' \"$value\" >&2";
        if (missingMode) script =
            @"case `absent-command-240 2>&1` in\n"
             "  *'absent-command-240: not found') ;;\n"
             "  *) exit 3 ;;\n"
             "esac\n"
             "captured=$(absent-command-240 2>&1)\n"
             "[ \"$?\" -eq 127 ] || exit 4\n"
             "case $captured in\n"
             "  *'absent-command-240: not found') ;;\n"
             "  *) exit 5 ;;\n"
             "esac\n"
             "absent-command-240 </dev/null >/dev/null 2>/dev/null\n"
             "[ \"$?\" -eq 127 ] || exit 6\n"
             "read -r value || exit 7\n"
             "printf 'INPUT=%s\\n' \"$value\"\n"
             "printf 'stderr restored\\n' >&2";
        if (groupMode) script =
            @"group=$0.group\n"
             "nested=$0.nested\n"
             "{\n"
             "  read -r value && printf 'outer:%s\\n' \"$value\" &&\n"
             "  { printf 'inner\\n'; printf 'inner stderr\\n' >&2; } >\"$nested\" 2>&1 &&\n"
             "  printf 'pipeline\\n' | head -n 1 &&\n"
             "  printf 'last\\n'\n"
             "} >\"$group\" 2>&1 <<'GROUP'\n"
             "local-input\n"
             "GROUP\n"
             "[ \"$?\" -eq 0 ] || exit 3\n"
             "if { false && printf 'unexpected\\n'; } >>\"$group\"; then exit 4; fi\n"
             "{\n"
             "  if { printf 'unexpected\\n'; } >>\"$group\" 2>\"$group/missing\"; then exit 5; fi\n"
             "} 2>/dev/null\n"
             "( { printf 'before exit\\n'; exit 7; } >>\"$group\" )\n"
             "[ \"$?\" -eq 7 ] || exit 6\n"
             "read -r value || exit 7\n"
             "printf 'INPUT=%s\\n' \"$value\"\n"
             "printf 'stderr restored\\n' >&2\n";
        if (heredocMode) script =
            @"out=$0.heredoc\n"
             "printf 'prefix\\n' >\"$out\" || exit 3\n"
             "{\n"
             "  while IFS= read -r line; do printf '%s\\n' \"$line\"; done\n"
             "  printf 'group stderr\\n' >&2\n"
             "} >>\"$out\" 2>&1 <<HEREDOC\n"
             "MAKE=make\n"
             "version=`printf '2.5.4\\n' | head -n 1`\n"
             "mode=$(printf shared)\n"
             "HEREDOC\n"
             "[ \"$?\" -eq 0 ] || exit 4\n"
             "read -r value || exit 5\n"
             "printf 'INPUT=%s\\n' \"$value\"\n"
             "printf 'stderr restored\\n' >&2\n";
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
        if (groupMode || heredocMode) replaceCommand(@"head", @"input_first_line_main", false);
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
        char diagnostic[64] = {0};
        size_t diagnosticBytes = fread(diagnostic, 1, sizeof diagnostic - 1, unusedStream);
        BOOL diagnosticMatches = (missingMode || groupMode || heredocMode) ?
            diagnosticBytes == sizeof "stderr restored\n" - 1 && !strcmp(diagnostic, "stderr restored\n") :
            (redirMode ? diagnosticBytes != 0 : diagnosticBytes == 0);
        BOOL passed = status == 0 && bytes == 19 && !strcmp(actual, "INPUT=caller-input\n") &&
            diagnosticMatches && before == after;
        rewind(input);
        passed = passed && fgetc(input) == (redirMode ? 'f' : 'c');
        if (groupMode) {
            NSString *groupPath = [path stringByAppendingString:@".group"];
            NSString *nestedPath = [path stringByAppendingString:@".nested"];
            NSString *group = [NSString stringWithContentsOfFile:groupPath encoding:NSUTF8StringEncoding error:NULL];
            NSString *nested = [NSString stringWithContentsOfFile:nestedPath encoding:NSUTF8StringEncoding error:NULL];
            BOOL contentsMatch = [group isEqualToString:@"outer:local-input\npipeline\nlast\nbefore exit\n"] &&
                [nested isEqualToString:@"inner\ninner stderr\n"];
            dprintf(STDERR_FILENO, "compound redirect contents: %s\n", contentsMatch ? "PASS" : "FAIL");
            passed = passed && contentsMatch;
            unlink(groupPath.fileSystemRepresentation);
            unlink(nestedPath.fileSystemRepresentation);
        }
        if (heredocMode) {
            NSString *outPath = [path stringByAppendingString:@".heredoc"];
            NSData *contents = [NSData dataWithContentsOfFile:outPath];
            const char expected[] = "prefix\nMAKE=make\nversion=2.5.4\nmode=shared\ngroup stderr\n";
            BOOL contentsMatch = [contents isEqualToData:[NSData dataWithBytes:expected length:sizeof expected - 1]];
            dprintf(STDERR_FILENO, "compound heredoc contents: %s\n", contentsMatch ? "PASS" : "FAIL");
            passed = passed && contentsMatch;
            unlink(outPath.fileSystemRepresentation);
        }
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
