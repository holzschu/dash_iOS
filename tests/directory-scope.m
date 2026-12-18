// Exercise inline directory scopes through catalog-routed Dash.
#import <Foundation/Foundation.h>
#import <ios_system/ios_system.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

static dispatch_semaphore_t entered[2], resumeScope[2], secondLeft;

static const struct mach_header *loadedImage(const char *suffix)
{
    size_t suffixLength = strlen(suffix);
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *path = _dyld_get_image_name(i);
        size_t length = strlen(path);
        if (length >= suffixLength && !strcmp(path + length - suffixLength, suffix))
            return _dyld_get_image_header(i);
    }
    return NULL;
}

static BOOL waitFor(dispatch_semaphore_t semaphore)
{
    return dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
}

int directory_scope_gate(int argc, char **argv)
{
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "search-only")) {
        if (chmod(".", 0111) || access(".", X_OK) || !access(".", R_OK)) {
            dprintf(STDERR_FILENO, "Fixture must be searchable and unreadable\n");
            return 1;
        }
        return 0;
    }
    if (!strcmp(argv[1], "a-left")) {
        dprintf(STDERR_FILENO, "a left\n");
        dispatch_semaphore_signal(resumeScope[1]);
        return waitFor(secondLeft) ? 0 : 1;
    }
    if (!strcmp(argv[1], "b-left")) {
        dprintf(STDERR_FILENO, "b left\n");
        dispatch_semaphore_signal(secondLeft);
        return 0;
    }
    if (strcmp(argv[1], "a") && strcmp(argv[1], "b")) return 2;
    int slot = argv[1][0] == 'b';
    const struct mach_header *outer = loadedImage("/dash.framework/dash");
    const struct mach_header *sibling = loadedImage("/dashA.framework/dashA");
    BOOL imagesMatch = outer && (slot ? sibling && sibling != outer : sibling == NULL);
    dprintf(STDERR_FILENO, "%s entered: dash=%p dashA=%p %s\n",
            argv[1], (const void *)outer, (const void *)sibling, imagesMatch ? "PASS" : "FAIL");
    dispatch_semaphore_signal(entered[slot]);
    if (!waitFor(resumeScope[slot])) {
        dprintf(STDERR_FILENO, "%s gate timed out\n", argv[1]);
        return 1;
    }
    return imagesMatch ? 0 : 1;
}

struct shell_run {
    const char *session;
    FILE *input, *output, *error;
    void *owner;
    pid_t pid;
};

static BOOL prepare(struct shell_run *run, NSString *root)
{
    ios_switchSession(run->session);
    ios_setDirectoryURL([NSURL fileURLWithPath:root isDirectory:YES]);
    ios_setenv("PATH", root.fileSystemRepresentation, 1);
    if (!run->input) run->input = tmpfile();
    if (!run->output) run->output = tmpfile();
    if (!run->error) run->error = tmpfile();
    if (!run->input || !run->output || !run->error ||
        ashell_register_owned_streams(run->input, run->output, run->error, &run->owner)) return NO;
    ios_setStreams(run->input, run->output, run->error);
    return YES;
}

static void launch(struct shell_run *run, NSString *command)
{
    ios_switchSession(run->session);
    thread_stdin = run->input;
    thread_stdout = run->output;
    thread_stderr = run->error;
    run->pid = ios_fork();
    ios_system(command.UTF8String);
    thread_stdin = stdin;
    thread_stdout = stdout;
    thread_stderr = stderr;
}

static BOOL finish(struct shell_run *run, const char *expected)
{
    ios_waitpid(run->pid);
    ashell_wait_owned_streams(run->owner);
    int status = ios_getCommandStatus();
    rewind(run->output);
    rewind(run->error);
    char actual[128] = {0}, diagnostic[128] = {0};
    size_t bytes = fread(actual, 1, sizeof actual - 1, run->output);
    size_t diagnosticBytes = fread(diagnostic, 1, sizeof diagnostic - 1, run->error);
    BOOL passed = status == 0 && bytes == strlen(expected) && !strcmp(actual, expected) && !diagnosticBytes;
    ashell_unregister_owned_streams(&run->owner);
    ios_setStreams(stdin, stdout, stderr);
    int inputClose = fclose(run->input), outputClose = fclose(run->output), errorClose = fclose(run->error);
    passed = passed && !inputClose && !outputClose && !errorClose;
    dprintf(STDERR_FILENO, "%s completed: status=%d stdout=[%s] stderr=[%s] %s\n",
            run->session, status, actual, diagnostic, passed ? "PASS" : "FAIL");
    return passed;
}

static NSString *commandFor(NSString *slot)
{
    return [NSString stringWithFormat:
        @"dash -c '(cd . || exit 10; scope-gate %@ || exit 11; cd %@ || exit 12; [ -f %@-inside ] || exit 13; printf \"%@ inside\\n\"); "
         "status=$?; [ \"$status\" -eq 0 ] || exit \"$status\"; "
         "[ -f outside ] || exit 14; printf \"%@ outside\\n\"; scope-gate %@-left'", slot, slot, slot, slot, slot, slot];
}

static int searchOnly(NSString *root)
{
    struct shell_run run = {.session = "search-only"};
    if (!prepare(&run, root)) return 2;
    joinMainThread = false;
    launch(&run,
        @"dash -c 'destination=\"$PWD/b\"; cd a && scope-gate search-only && "
         "[ -f a-inside ] || exit 10; "
         "(cd \"$destination\" || exit 11; [ -f b-inside ] || exit 12; "
         "printf \"inside\\n\"); status=$?; "
         "[ \"$status\" -eq 0 ] || exit \"$status\"; "
         "[ -f a-inside ] || exit 13; printf \"restored\\n\"'");
    BOOL passed = finish(&run, "inside\nrestored\n");
    if (chmod([root stringByAppendingPathComponent:@"a"].fileSystemRepresentation, 0700)) return 2;
    return passed ? 0 : 1;
}

static int openDescriptors(void)
{
    int count = 0;
    for (int fd = 0; fd < 256; ++fd)
        if (fcntl(fd, F_GETFD) >= 0) ++count;
    return count;
}

static BOOL cwdMatches(NSString *path)
{
    struct stat cwd, expected;
    return !stat(".", &cwd) && !stat(path.fileSystemRepresentation, &expected) &&
        cwd.st_dev == expected.st_dev && cwd.st_ino == expected.st_ino;
}

static int cancelCommand(NSString *root, BOOL substitution)
{
    if (substitution && !dlsym(RTLD_DEFAULT, "ios_exchangeChildStreams")) {
        dprintf(STDERR_FILENO, "cancel-substitution requires ios_exchangeChildStreams\n");
        return 2;
    }
    int input[2], output[2];
    if (pipe(input) || pipe(output)) return 2;
    struct shell_run run = {
        .session = substitution ? "cancel-substitution" : "cancel",
        .input = fdopen(input[0], "r"),
        .output = fdopen(output[1], "w"),
    };
    if (substitution) {
        run.error = run.output;
        run.output = NULL;
    }
    FILE *ready = fdopen(output[0], "r");
    if (!run.input || (!run.output && !run.error) || !ready || !prepare(&run, root)) return 2;
    int callerFDs[] = {fileno(run.input), fileno(run.output), fileno(run.error)};
    int before = openDescriptors();
    joinMainThread = false;
    // Leave cwd restoration to Dash so ios_system cannot mask a leak.
    backgroundCommandList = @[@"dash *"];
    NSString *command = substitution
        ? @"dash -c 'printf x | case $(printf \"ready\\n\" >&2 && read -r line) in *) :;; esac'"
        : @"dash -c 'cd a && (cd .. && (cd b && printf \"ready\\n\" && read -r line))'";
    launch(&run, command);
    char marker[16];
    NSString *inside = substitution ? root : [root stringByAppendingPathComponent:@"b"];
    if (!fgets(marker, sizeof marker, ready) || strcmp(marker, "ready\n") ||
        !cwdMatches(inside)) {
        dprintf(STDERR_FILENO, "%s: command did not reach its blocking read\n", run.session);
        return 2;
    }

    if (ashell_cancel_owned_streams(run.owner)) return 2;
    ios_waitpid(run.pid);
    ashell_wait_owned_streams(run.owner);
    NSString *expected = substitution ? root : [root stringByAppendingPathComponent:@"a"];
    BOOL restored = cwdMatches(expected);
    if (!restored)
        dprintf(STDERR_FILENO, "cancel: cwd=[%s] expected=[%s]\n",
                NSFileManager.defaultManager.currentDirectoryPath.fileSystemRepresentation,
                expected.fileSystemRepresentation);
    int after = openDescriptors();
    BOOL borrowed = YES;
    for (size_t i = 0; i < sizeof callerFDs / sizeof *callerFDs; ++i)
        borrowed &= fcntl(callerFDs[i], F_GETFD) >= 0;
    BOOL passed = restored && before == after && borrowed;
    dprintf(STDERR_FILENO, "%s: cwd=%s fd=%d/%d borrowed=%s %s\n", run.session,
            restored ? "restored" : "changed", before, after, borrowed ? "open" : "closed",
            passed ? "PASS" : "FAIL");
    if (!borrowed) return 1;
    ashell_unregister_owned_streams(&run.owner);
    ios_setStreams(stdin, stdout, stderr);
    fclose(run.input);
    fclose(run.output);
    fclose(run.error);
    fclose(ready);
    close(input[1]);
    return passed ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        BOOL searchOnlyScenario = argc == 3 && !strcmp(argv[2], "search-only");
        BOOL cancelScenario = argc == 3 && !strcmp(argv[2], "cancel");
        BOOL substitutionScenario = argc == 3 && !strcmp(argv[2], "cancel-substitution");
        if (argc != 2 && !searchOnlyScenario && !cancelScenario && !substitutionScenario) return 2;
        alarm(20);
        NSFileManager *files = NSFileManager.defaultManager;
        NSURL *original = [NSURL fileURLWithPath:files.currentDirectoryPath isDirectory:YES];
        NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        for (NSString *slot in @[@"a", @"b"]) {
            NSString *directory = [root stringByAppendingPathComponent:slot];
            NSString *inside = [directory stringByAppendingPathComponent:[slot stringByAppendingString:@"-inside"]];
            if (![files createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:NULL] ||
                ![files createFileAtPath:inside contents:NSData.data attributes:nil])
                return 2;
        }
        NSString *marker = [root stringByAppendingPathComponent:@"scope-gate"];
        if (![files createFileAtPath:[root stringByAppendingPathComponent:@"outside"] contents:NSData.data attributes:nil] ||
            ![files createFileAtPath:marker contents:NSData.data attributes:nil] || chmod(marker.fileSystemRepresentation, 0755))
            return 2;
        initializeEnvironment();
        if (addCommandList([NSString stringWithUTF8String:argv[1]])) return 2;
        replaceCommand(@"scope-gate", @"directory_scope_gate", false);
        if (searchOnlyScenario || cancelScenario || substitutionScenario) {
            int result = searchOnlyScenario ? searchOnly(root) : cancelCommand(root, substitutionScenario);
            ios_setDirectoryURL(original);
            if (![files removeItemAtPath:root error:NULL]) return 2;
            alarm(0);
            return result;
        }
        struct shell_run runs[2] = {{.session = "scope-a"}, {.session = "scope-b"}};
        for (int i = 0; i < 2; ++i) {
            entered[i] = dispatch_semaphore_create(0);
            resumeScope[i] = dispatch_semaphore_create(0);
            if (!prepare(&runs[i], root)) return 2;
        }
        secondLeft = dispatch_semaphore_create(0);
        joinMainThread = false;
        launch(&runs[0], commandFor(@"a"));
        if (!waitFor(entered[0])) return 1;
        launch(&runs[1], commandFor(@"b"));
        if (!waitFor(entered[1])) return 1;

        // Both scopes are open. A unwinds, then its outer gate releases B.
        // Keep A alive until B has unwound too, so no session cleanup
        // overlaps either scope's cwd changes.
        ios_switchSession(runs[0].session);
        dispatch_semaphore_signal(resumeScope[0]);
        BOOL first = finish(&runs[0], "a inside\na outside\n");
        ios_switchSession(runs[1].session);
        BOOL second = finish(&runs[1], "b inside\nb outside\n");
        ios_setDirectoryURL(original);
        if (![files removeItemAtPath:root error:NULL]) return 2;
        alarm(0);
        return first && second ? 0 : 1;
    }
}
