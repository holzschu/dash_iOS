# Native pipeline regressions

`pipelines.m` runs the real Dash entry through the public ios_system command boundary. It registers a native first-line reader, creates its executable PATH marker and captures caller-owned output. The root and pipeline commands use detached ios_system dispatch and the caller waits for final cleanup. Each case runs in a fresh process, as the stock interpreter loader resets each library between invocations. An alarm bounds hangs at five seconds.

Use an arm64 Simulator ios_system framework built from qualified commit `61c9ce41bc6f43fd7882fae037f56a5e482051da` (host policy stack including the direct-interruption prerequisite from holzschu/ios_system#201 and the caller-owned command-tree API from #181). The pipeline results in this section use that framework; use its matching headers and command dictionary. Build Dash with its stock autotools route; the following commands exercise noninteractive evaluation without libedit. They use a disposable build directory so generated files stay out of the source tree:

```sh
mkdir -p .build/dash .build/probe/Frameworks
cp -R "$IOS_SYSTEM_FRAMEWORK_ROOT/ios_system.framework" .build/probe/Frameworks/
rsync -a --exclude .git --exclude .build --exclude tests --exclude '*.zip' ./ .build/dash/
source_root="$PWD"
simulator_sdk=$(xcrun --sdk iphonesimulator --show-sdk-path)
host_sdk=$(xcrun --sdk macosx --show-sdk-path)
```

Run the configure/build commands from `.build/dash`:

```sh
autoreconf -fi
flags="-std=gnu11 -target arm64-apple-ios15.0-simulator -isysroot $simulator_sdk -DJOBS=0 -Dstat64=stat -Dlstat64=lstat -Dfstat64=fstat -DUSE_GLIBC_STDIO=1 -DFLUSHERR=1 -I$PWD"
./configure CC=clang CXX=clang++ CC_FOR_BUILD="clang -std=gnu11 -isysroot $host_sdk -DJOBS=0" CFLAGS="$flags" CPPFLAGS="$flags" CXXFLAGS="$flags" LDFLAGS="-target arm64-apple-ios15.0-simulator -isysroot $simulator_sdk -dynamiclib -F$source_root/.build/probe/Frameworks -framework ios_system" --build=x86_64-apple-darwin --host=armv8-apple-darwin cross_compiling=yes
make -j2
```

Return to the repository root, copy the prerequisite's `Resources/commandDictionary.plist` beside the probe executable, then compile and run:

```sh
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator -isysroot "$simulator_sdk" -fobjc-arc -Wall -Wextra -Wno-unused-parameter -F .build/probe/Frameworks -framework ios_system -framework Foundation -Wl,-rpath,@executable_path/Frameworks -Wl,-export_dynamic tests/pipelines.m -o .build/probe/pipelines
for scenario in group compound-stdin early-reader heredoc heredoc-512 heredoc-513 subshell-next subshell-status subshell-output subshell-output-exit subshell-exec-stdin substitution-exec-stdin substitute-child substitute-bindings substitute-exit substitute-error substitute-parameters compound-exec-stdin compound-dup-stdin compound-dup-closed exec-stdin-file exec-stdin-pipe closed-stdout wasm-producer-eof wasm-producer-fails wasm-consumer-skips pipeline-environment pipeline-error-unwind pipeline-error-next pipeline-error-missing pipeline-error-middle pipeline-error-both pipeline-error-input-redirect command-consumer pipeline-empty-eval pipeline-empty-eval-middle pipeline-exec-producer pipeline-exec-substitution pipeline-exec-producer-seven pipeline-exec-last-seven pipeline-exec-errexit pipeline-exec-compound-errexit pipeline-exec-middle pipeline-exec-prefix pipeline-exec-producer-scope pipeline-exec-producer-redirect pipeline-exec-compound-redirect pipeline-exec-compound-middle-redirect pipeline-exec-compound-final-redirect pipeline-exec-compound-reader pipeline-exec-after-builtin pipeline-exec-reader-after-builtin pipeline-exec-closed-stdin pipeline-exec-group-output pipeline-exec-subshell pipeline-exec-stage-parameters pipeline-exec-stage-parameters-error pipeline-exec-consumer-stdin pipeline-exec-consumer-redirect pipeline-exec-middle-redirect pipeline-exec-producer-missing pipeline-exec-consumer-missing direct-exec-redirect direct-exec-zero direct-exec-seven unset-semantics unset-environment; do
    xcrun simctl spawn "$SIMULATOR_UDID" "$PWD/.build/probe/pipelines" "$PWD/.build/dash/src/dash" "$scenario"
done
```

With an ios_system framework exporting `ios_exchangeChildStreams`, also run:

```sh
for scenario in nested-case pipeline-dup-stdin pipeline-exec-last-zero pipeline-exec-group-file pipeline-exec-group-heredoc pipeline-exec-closed-stdin-read pipeline-exec-stage-file; do
    xcrun simctl spawn "$SIMULATOR_UDID" "$PWD/.build/probe/pipelines" "$PWD/.build/dash/src/dash" "$scenario"
done
```

In `nested-case`, the middle stage expands a command substitution before choosing a reader. Both readers require EOF after the producer's single line. The redirected group input cases use the exchange API to close the pending pipe reader before the file or heredoc replaces it. On a framework without the symbol, both cases still return status 7 and print both lines, with the descriptor count increasing from 7 to 8.

`subshell-exec-stdin` binds distinct files with `exec` in the caller and an inline subshell. It expects `inner` followed by `outer`, each on its own line. `closed-stdout` expects `printf hidden >&-` to return 1, emit no caller output, and leave the next commands able to write. Both cases check the final Dash status, exact caller stdout and open descriptor counts.

`substitution-exec-stdin` verifies that an `exec` inside a command substitution preserves the caller input, including a substitution expanded between redirects in the same `exec` command. `compound-exec-stdin` verifies that `exec` inside a group supersedes the group input until group exit, then restores caller input. Both check exact stdout, status and descriptor counts.

`exec-stdin-file` and `exec-stdin-pipe` run the native `first-line` command twice in sequence after `exec` binds stdin. The fixture uses `getline`. The inputs are a regular file and a short pipe-backed heredoc. Both cases require `one` and `two` with newlines, status 0 and unchanged descriptor counts.

`compound-dup-stdin` checks that `3<&0` binds persistent stdin and then honors an input redirect earlier in the same list. `compound-dup-closed` checks that a nested alias from closed stdout fails with status 2 and a bad-descriptor diagnostic, leaving caller stdout empty. Both check descriptor counts.

`pipeline-dup-stdin` uses `3<&0 <&3` on a native consumer, then reads caller stdin. It expects the producer line and the caller line in order, and requires the optional `ios_exchangeChildStreams` export. `subshell-output` checks that two writes inside a redirected subshell both reach its file and the next write reaches caller stdout. `subshell-output-exit` also requires the subshell to preserve an explicit exit status of 7. These cases check status and descriptor counts.

`substitute-child` and `substitute-exit` use `exec` to dispatch a registered native command from a command substitution. The caller must print the captured `ok` and status 0 or 7, with no extra output, diagnostics, or open descriptors. The status-7 case dispatches through `eval` and continues on the next line of the outer script. `substitute-error` checks that an invalid export still propagates status 2 and its diagnostic. `substitute-parameters` checks that `shift` and `set --` inside a command substitution preserve the caller's positional arguments.

`pipeline-exec-*` exercises `exec` in producer, middle and final stages through native commands. It checks pipeline continuation, substitution capture, the final reader status, and `set -e` with that status. `pipeline-exec-last-zero` also verifies that the final stage can alias pipe input and that its environment assignment and descriptor alias are scoped to that stage. `direct-exec-zero` and `direct-exec-seven` require a standalone `exec` to end the shell with the native command status. These cases check exact output and descriptor counts.

`pipeline-exec-prefix` and `pipeline-exec-producer-scope` check the child command environment and restoration of caller variables, directory and fd 7. The producer, middle and consumer redirect cases require a missing-input diagnostic and pipeline continuation according to the final stage status. The compound redirect cases check that a failed `exec` skips the rest of its group in the producer, middle or final stage while the outer list continues. `pipeline-exec-consumer-stdin` checks that an operandless `exec </dev/null` in the consumer leaves the caller able to read its original input. The missing-command cases require the runtime diagnostic and final stage statuses of 1 and 127. `direct-exec-redirect` checks that the same redirect failure ends a standalone shell with status 2.

`pipeline-exec-closed-stdin` requires `printf x | { exec 0<&-; exec envprobe seven; }` to print `ok` and return 7 with unchanged descriptor counts. `pipeline-exec-closed-stdin-read` uses a native reader that requires `EBADF` from stdin and checks the same status and descriptor counts.

`pipeline-exec-stage-file` gives the parent and the deferred stage distinct `exec` stdin files. The first two consumers must read the pipe, the stage that rebinds stdin must read its own file, and the final reader must still read the parent's file. The fixture checks exact stdout, status 0 and unchanged descriptor counts.

`pipeline-exec-compound-reader` verifies that the reader gets its input, skips the remainder of its group after `exec`, and returns status 7 to the outer list. The positional-parameter cases exercise `shift` and `set --` in a producer and check the original caller arguments after normal completion and after an `exec` redirect error.

`pipeline-empty-eval` runs `printf x | eval '' 2>&1` and requires status 0, empty stdout and an unchanged descriptor count. `pipeline-empty-eval-middle` adds a final reader that requires EOF, and expects status 1, empty stdout and an unchanged descriptor count. The stderr duplicate can leak in the final stage or keep the next stage's pipe open in the middle stage.

`pipeline-exec-group-output` redirects a consumer group's output to a file and requires the native reader's exact bytes in that file. `pipeline-exec-subshell` checks reader output through a parenthesized consumer. Both require status 7, exact continuation output, empty stderr, and an unchanged descriptor count. `pipeline-exec-group-file` and `pipeline-exec-group-heredoc` use a native reader before the deferred `exec` and require both lines from the group's redirected input, including a pipe-backed heredoc.

`pipeline-error-missing` requires a diagnostic and status 127 from a missing reader, then runs another pipeline in the same shell. `pipeline-error-middle` requires the final reader to see EOF and return 1 even when the producer succeeds. `pipeline-error-both` requires status 127 from a missing reader even when the producer rejects an invalid export. All three check open descriptors and foreground restoration.

`pipeline-error-input-redirect` runs an external producer with a missing input file and appends the reader's output to a scratch file. It requires the missing-input diagnostic, an empty append file, and the reader's EOF status 1. The shell then runs another pipeline and reads the caller's stdin. The probe expects status 0, 25 stdout bytes, unchanged descriptor counts, and restored foreground state within the five-second alarm.

The grouped producer, early-reader, heredoc and subshell cases check complete output, EOF handling and continuation after a subshell exits. Their expected results are `group: status=0 bytes=4`, `early-reader: status=0 bytes=2`, `heredoc: status=0 bytes=4`, `subshell-next: status=0 bytes=5`, and `subshell-status: status=7 bytes=0`, `wasm-producer-eof: status=0 bytes=5`, `wasm-producer-fails: status=0 bytes=7` and `wasm-consumer-skips: status=0 bytes=5`, each with `PASS`. The environment and unwind cases report `pipeline-environment: status=0 bytes=51` and `pipeline-error-unwind: status=1 bytes=0`, also with `PASS`. These checks do not qualify interactive libedit hooks or physical-device behavior.

The `pipeline-environment` case registers a native envprobe command. It first checks that an unexported `FOO=private` reaches both direct and pipeline commands, preserving the existing direct-command behavior. It then exports `FOO=outer`, checks a direct inline assignment and a pipeline inline assignment, and verifies that each leaves the caller at `outer`. The exact output is `private`, `private`, `outer`, `inner`, `outer`, `outer`, `pipe`, `outer`, each followed by a newline (51 bytes). The pre-correction EV_NOFORK consumer omits the shell environment; the same fixture fails against it. This uses the real Dash/ios_system command boundary and checks status and output, without changing fork or pipe ownership.

The `wasm-*` cases register a stand-in `wasm` command that stacks its call and blocks, as a-Shell does, until the caller's wait runs the stack, producer first. `wasm-producer-eof` runs `wasm emit | wasm drain`: the consumer prints the number of bytes it read, `4096`, so the output is `4096` and a newline (5 bytes). Without ios_system owning a simple external producer's pipe in `eval_pipeline_producer`, the producer's write end stays open, the consumer never sees EOF and the alarm fires. `wasm-producer-fails` (`wasm fail | wasm drain; printf next`) and `wasm-consumer-skips` (a consumer that exits without reading, so the producer writes into a closed pipe) check that the enclosing shell survives and runs the next command.

# Socket command input

`socket-input.m` is an embedding consumer of Dash's real entry and the public ios_system APIs. It supplies caller-owned socket streams and optional foreground-input callbacks. The registered `socket-cat` command reads an actual pipe; its CR, Ctrl-D and escape bytes bypass the line editor. Cancellation uses the published foreground PID to cancel that reader, including inside `eval`, and then runs another command. It does not qualify nested interpreter loading or a complete TUI.

Build with the input-lease API from holzschu/ios_system#183, session preservation from #184, native descriptor detection from #182, and the pipeline prerequisite from holzschu/dash_iOS#1. The native framework used for these checks also includes ios_system#179. Use a framework built from those commits, its matching command dictionary, and a Simulator you own. The libedit dependency must include `libedit-socket.patch`: upstream libedit's NO_TTY path otherwise bypasses editing even with a custom reader.

Build and audit all six XCFramework ZIPs with Xcode, jq and the ncurses 6.6 host tools. Put the directory containing the 6.6 `tic` and `infocmp` first in `PATH`, ahead of any other ncurses version. Both `tic -V` and `infocmp -V` must report ncurses 6.6 (a build date suffix is fine).

```sh
bash build_dash.sh
```

This builds and checks arm64 iOS and arm64/x86_64 Simulator at deployment target 15. The ZIPs, checksums and audit are under `.build/dash-xcframeworks/dist`. The negative check changes the Simulator metadata in a temporary ZIP and verifies that the audit rejects it.

`-load_hidden` keeps both archives' globals local to each framework. The terminal descriptions are compiled in; no runtime terminfo database is needed. For the socket probe, put the matching x86_64 Simulator `ios_system.framework` in `.build/probe/Frameworks` and its command dictionary beside the probe. Set `SIMULATOR_UDID` to a booted x86_64-capable Simulator:

```sh
xcrun --sdk iphonesimulator clang -target x86_64-apple-ios15.0-simulator -fobjc-arc -Wall -Wextra -Wno-unused-parameter -F .build/probe/Frameworks -framework ios_system -framework Foundation -Wl,-rpath,@executable_path/Frameworks -Wl,-export_dynamic tests/socket-input.m -o .build/probe/socket-input
for scenario in line context foreground delete forward-delete raw cancel nested-cancel resize screen-terminal repeat; do
    xcrun simctl spawn "$SIMULATOR_UDID" "$PWD/.build/probe/socket-input" "$PWD/.build/dash-xcframeworks/slices/Release-iphonesimulator/dash.framework/dash" "$scenario" || {
        printf 'Socket probe failed: %s\n' "$scenario" >&2
        exit 1
    }
done
```

The `line` case checks UTF-8 input and Return; `context` checks the command-session environment. `foreground` checks reader EOF, `delete` keeps the idle shell alive after Ctrl-D, and `raw` checks exact control bytes. Both cancellation cases keep the reader's input writer open until cancellation completes. `resize` changes the session dimensions from 80×24 to 40×12 while input is pending, verifies event consumption and checks that the redraw emits column 29 before completing the line. `repeat` loads, runs and closes Dash eight times in one process. Every case requires the same shell to print `NEXT_OK` before exiting. An alarm bounds a run at twelve seconds. `forward-delete` checks that Ctrl-D removes the character after the cursor in Emacs mode. `completion` uses Tab to complete an escaped filename in the shell's working directory, then checks that two Tabs on 101 matches leave the pane ready for more input rather than reading from the host's stdin.

The optional foreground-PID exchange callback works without socket opt-in. The other callbacks require `ASHELL_IOS_SOCKET_INPUT=1`. Embedding processes may export:

```c
int ashell_pane_begin_foreground_input(FILE **input, void **lease);
int ashell_pane_end_foreground_input(void *lease);
int ashell_pane_exchange_foreground_pid(int pid);
int ashell_pane_wait_editor_input(FILE *input);
```

Begin installs a borrowed command stream and returns a lease; end waits for its users before closing it. Both return zero on success or an errno value. Dash restores its editor input and retires the lease when evaluation raises a shell exception. Background evaluation does not acquire foreground input. PID exchange returns the previous PID; negative PIDs identify shell waiters and must never be cancellation targets. The editor wait callback returns 0 for ready input, 1 for resize plus ready input, 2 for resize only, or a negative errno. Update the command thread's COLUMNS/LINES before returning a resize event. The callback runs before the builtin Unicode reader, so it must account for the consumer's input buffering. Without the optional exports, Dash retains its regular evaluation path.

The `pipeline-error-unwind` case supplies the application's optional foreground-PID exchange callback. A producer builtin rejects an invalid export name, unwinds the pipeline and lets its first-line consumer finish without input. The real Dash command returns the native consumer's EOF status 1 with empty output, and the application callback must be back at its initial idle value. The pre-correction pipeline leaves a stale cancellation target. This checks the optional embedding callback contract without asserting the order of internal calls.

The 14 pipeline modes include `command-consumer`, which checks that the native command behind `command first-line` receives `x` and a newline, returns status 0 and leaves the descriptor count unchanged. `pipeline-error-unwind` also requires an unchanged descriptor count. `pipeline-error-next` appends `printf next` after that error and requires the same status 1 and empty output: the dash_iOS baseline also aborts the list (desktop dash runs the next command). Both error cases require foreground restoration and unchanged descriptors. `unset-semantics` and `unset-environment` check missing variables and valid child environment entries.

# Nested login profile

`login-profile.m` runs real commands through ios_system with six Dash frameworks. Its disposable `HOME/Documents/.profile` invokes an interactive child Dash. A noninteractive `dash -c` command and a script must skip the profile. Seven explicit `dash -lc` invocations and one interactive `dash -ic` invocation without an inherited marker must each read the profile once and capture exactly `CHILD_OKROOT_OK`. The combined output must be exactly `COMMAND_OKSCRIPT_OK` followed by those eight pairs (139 bytes), with no stderr and caller streams left open until the fixture closes them. The eight login roots also exercise reuse beyond the six interpreter slots. The fixture applies and checks the stock `alias sh dash` command to match the embedding app's dispatch configuration. The twenty-second alarm bounds recursion or a stalled wait.

Prepare a probe bundle directory with `Frameworks/ios_system.framework`, all six same-source `dash`, `dashA` through `dashE` frameworks, and ios_system's `Resources/commandDictionary.plist` beside the executable. Use the caller-owned stream prerequisite described above. Build and run with the selected Simulator:

```sh
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator -fobjc-arc -DNDEBUG -Wall -Wextra -Wno-unused-parameter -F "$PROBE/Frameworks" -framework ios_system -framework Foundation -Wl,-rpath,@executable_path/Frameworks tests/login-profile.m -o "$PROBE/login-profile"
for framework in "$PROBE"/Frameworks/*.framework; do codesign --force --sign - "$framework"; done
codesign --force --sign - "$PROBE/login-profile"
xcrun simctl spawn "$SIMULATOR_UDID" "$PROBE/login-profile"
```

The iOS login marker must be exported through Dash's variable table so a child inherits it. Login selection must happen after option parsing: noninteractive commands and scripts must not implicitly read the login profile. Removing only the exported Dash variable from the corrected code makes the interactive child reread the profile and exhaust the pool: `completed=0 bytes=66 visits=6 FAIL`, exit 1. With corrected login selection and marker export, it reports `completed=8 bytes=139 visits=8 PASS`, exit 0. This checks arm64 Simulator command behavior; physical-device startup remains a separate check.
# Input lifetime

`input-lifetime.m` runs Dash through the public ios_system entry with real caller-owned input/output/error streams. The `borrowed` case runs a command string; `script` runs an owned temporary script. Both read caller input, check exact output and empty stderr, compare open descriptor counts, then rewind and read the original input again before closing all three streams.

`stdout-alias` redirects a command group's descriptor 9 from the caller's stdout, then writes through it. It checks that the bytes reach the caller's output stream and that the original descriptor is restored. Without mapping the source descriptor to the thread-local stream, the output goes to the process stdout and the case fails.

`stderr-dup` writes through `>&2` and checks exact caller stderr and empty stdout. Without the thread-local source mapping, the output goes to process stderr and builtin cleanup closes that process descriptor.

`script-fd` holds an unrelated host file at descriptor 7 and runs a script containing `exec 7<&0 </dev/null`. It checks that stdin reaches EOF, nested redirections restore the logical descriptor, and `exec <&7 7<&-` restores the caller input and closes the logical alias. It also checks the host file contents and open descriptor count. A read from the closed alias must report a redirection error.

`missing-redir` captures the diagnostic from a missing command in backquotes and in an assignment, checks status 127 for the assignment and a directly redirected invocation, then reads caller stdin and writes to caller stdout and stderr. It also checks the open descriptor count after Dash exits. The alarm bounds the capture if a duplicate writer prevents EOF.

`compound-redir` checks the exact files from a redirected group and its nested group, including output from an external pipeline stage. It also checks a false group status, a partially applied redirection that fails, and an exit from a redirected group inside a subshell. The caller streams and descriptor count must survive. The fixture registers a first-line reader as `head` so the pipeline uses ordinary ios_system dispatch without requiring the app's command frameworks.

`compound-heredoc-substitution` checks that an append redirect and its `2>&1` duplicate survive a pipeline and a second substitution in a later heredoc. It compares the complete appended file byte for byte, checks the next commands' caller streams, and requires an unchanged descriptor count. The harness uses the same `head` fixture and a five-second alarm.

Build as for `pipelines.m`, replacing the source and executable name with `input-lifetime.m` and `input-lifetime`. Run each case in a fresh process:

```sh
for scenario in borrowed script stdout-alias stderr-dup script-fd missing-redir compound-redir compound-heredoc-substitution; do
    xcrun simctl spawn "$SIMULATOR_UDID" "$PWD/.build/probe/input-lifetime" "$PWD/.build/dash/src/dash" "$scenario"
done
```

Before the borrowed-input fix, `borrowed` exits 1 with descriptors `8/7` and input close `-1`; `script` remains green with `8/8`. With the fix, both exit 0 with descriptors `8/8`, successful stream closes and `PASS`.

# Environment reentry

`environment-reentry.m` loads one Dash image and invokes its real entry through ios_system on three successive command threads. The fixture supplies the embedding runtime's `environmentVariables` boundary for Dash, using page-backed `PATH` and `TERM` strings. After each command finishes, `mprotect(PROT_NONE)` retires its environment page. This makes a stale read on the next run deterministic. Upstream ios_system currently leaks the old strings; the fixture exercises the lifetime contract needed when those environments are freed.

Each run must print its current `PATH` and `TERM` and resolve an executable marker through `command -v`, with no stderr or command failure. The same image stays loaded throughout; fresh command threads reset its thread-local state. The final result must be `environment reentry: completed=3 bytes=... PASS`. Without the varinit reset, the second invocation reads the protected first environment: ios_system reports a bus error and the fixture exits 1 after one completed run.

Prepare the probe directory and build Dash as for `pipelines.m`, adding `-flat_namespace` to Dash's `LDFLAGS`. This allows the fixture executable to supply `environmentVariables`; calls outside the Dash thread delegate to the real runtime. Compile and run the fixture with the same ios_system framework:

```sh
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator -fobjc-arc -Wall -Wextra -Wno-unused-parameter -F .build/probe/Frameworks -framework ios_system -framework Foundation -Wl,-rpath,@executable_path/Frameworks -Wl,-export_dynamic tests/environment-reentry.m -o .build/probe/environment-reentry
codesign --force --sign - .build/probe/Frameworks/ios_system.framework
codesign --force --sign - .build/dash/src/dash
codesign --force --sign - .build/probe/environment-reentry
xcrun simctl spawn "$SIMULATOR_UDID" "$PWD/.build/probe/environment-reentry" "$PWD/.build/dash/src/dash"
```

# Overlapping directory scopes

`directory-scope.m` dispatches two root shells through the ios_system command catalog. Each shell enters an inline subshell and runs `cd .` before a native gate blocks it, so both directory scopes hold a saved directory. The gates force entry A, entry B, exit A, exit B and serialize the actual directory changes. Relative file markers verify the physical cwd after each change and after each scope exits. The probe requires distinct dyld image addresses for `dash` and `dashA`, exact stdout from each shell, empty stderr and two successful exits. The probe exercises per-image Dash state in one process. Worker cwd isolation comes from running one shell per extension process.

Use the arm64 simulator ios_system framework and command dictionary from the pipeline setup. Put two copies of the same arm64 simulator Dash dylib into a fresh probe directory. Give the copies distinct loader identities so ios_system can choose a separate interpreter slot for the second shell:

```sh
for slot in dash dashA; do
    mkdir -p "$PROBE/Frameworks/$slot.framework"
    image="$PROBE/Frameworks/$slot.framework/$slot"
    cp "$DASH_DYLIB" "$image"
    xcrun install_name_tool -id "@rpath/$slot.framework/$slot" "$image"
    codesign --force --sign - "$image"
done
cat > "$PROBE/dash-routing.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>dash</key><array>
<string>@rpath/dash.framework/dash</string><string>main</string><string></string><string>file</string>
</array></dict></plist>
PLIST
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator -fobjc-arc -Wall -Wextra -Wno-unused-parameter -F "$PROBE/Frameworks" -framework ios_system -framework Foundation -Wl,-rpath,@executable_path/Frameworks -Wl,-export_dynamic tests/directory-scope.m -o "$PROBE/directory-scope"
xcrun simctl spawn "$SIMULATOR_UDID" "$PROBE/directory-scope" "$PROBE/dash-routing.plist"
xcrun simctl spawn "$SIMULATOR_UDID" "$PROBE/directory-scope" "$PROBE/dash-routing.plist" search-only
xcrun simctl spawn "$SIMULATOR_UDID" "$PROBE/directory-scope" "$PROBE/dash-routing.plist" cancel
xcrun simctl spawn "$SIMULATOR_UDID" "$PROBE/directory-scope" "$PROBE/dash-routing.plist" cancel-substitution
```

The `cancel-substitution` case cancels a pipeline inside a `case` selector and checks that borrowed streams stay open and the descriptor count returns to baseline. The `cancel` case waits for a shell marker from inside two nested directory scopes, then cancels the owned Dash command tree while its stdin writer stays open. The public background-command list leaves cwd restoration to Dash. The probe checks the physical cwd against the directory entered before the scopes and compares open descriptor counts before dispatch and after cleanup.

# Libtool name-lister probe

Run each case in a fresh Dash invocation. The host control uses stock macOS Dash, a nonexistent PATH for the missing-command case, and the system tr for the pipeline:

```sh
timeout -k 1s 5s env LC_ALL=C PATH=/nonexistent /bin/dash tests/libtool-nm-probe.sh nm
timeout -k 1s 5s env LC_ALL=C PATH=/usr/bin:/bin /bin/dash tests/libtool-nm-probe.sh tr
```

Each case must print `BEGIN`, `RETURN`, and `PASS` on stdout, leave stderr empty, and exit 0. A missing `RETURN` after `BEGIN` at the deadline isolates the command substitution. A `RETURN` followed by a failure identifies a completed substitution with incorrect output or status.

On Full, use the same script with `dash libtool-nm-probe.sh nm` and `dash libtool-nm-probe.sh tr` under the configure environment. Give each invocation its own deadline and retain stdout, stderr, and exit status or cancellation receipt. The `nm` mode requires `nm` to be absent in that environment. Start with `nm` because LibYAML 0.2.7 configure:7286 executes that capture on Darwin. The `tr` case is independent because configure:7334 executes it only for MinGW or Windows builds. If `nm` passes but configure still stops at 7233, add markers bracketing the 7286 capture and the next `rm`, heredoc, and compiler commands at 7373–7388 in a separate configure copy.
