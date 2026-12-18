/* Link with the patched libedit archive. Run with TERM=xterm. */
#include <err.h>
#include <histedit.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char command[] = ": ECHO_PROBE_1300\n";

static int
socket_read(EditLine *editor, wchar_t *ch)
{
	void *data;
	if (el_get(editor, EL_CLIENTDATA, &data) != 0)
		errx(2, "cannot get socket input stream");
	int byte = fgetc(data);
	if (byte == EOF)
		return ferror(data) ? -1 : 0;
	*ch = byte;
	return 1;
}

static int
check_input(int use_socket)
{
	int fd[2];
	if ((use_socket ? socketpair(AF_UNIX, SOCK_STREAM, 0, fd) : pipe(fd)) != 0)
		err(2, "create input channel");
	if (isatty(fd[0]))
		errx(2, "expected a non-terminal input channel");
	if (write(fd[1], command, sizeof(command) - 1) != sizeof(command) - 1)
		errx(2, "could not write the complete command");
	if (close(fd[1]) != 0)
		err(2, "close input writer");

	FILE *input = fdopen(fd[0], "r");
	FILE *output = tmpfile();
	FILE *error = tmpfile();
	if (!input || !output || !error)
		err(2, "open fixture streams");
	EditLine *editor = el_init("dash", input, output, error);
	if (!editor)
		errx(2, "cannot initialize libedit");
	if (use_socket && (el_set(editor, EL_CLIENTDATA, input) != 0 ||
	    el_wset(editor, EL_GETCFN, socket_read) != 0))
		errx(2, "cannot configure socket reader");

	int length;
	const char *line = el_gets(editor, &length);
	if (!line || length != sizeof(command) - 1 || memcmp(line, command, length) != 0)
		errx(2, "libedit did not return the submitted command");
	el_end(editor);

	char rendered[256] = {0};
	rewind(output);
	size_t bytes = fread(rendered, 1, sizeof(rendered) - 1, output);
	if (!feof(output) || ferror(output) || ftell(error) != 0)
		errx(2, "invalid display capture or unexpected stderr");
	if (fclose(error) != 0 || fclose(output) != 0 || fclose(input) != 0)
		err(2, "close fixture streams");

	int pass = use_socket ? strstr(rendered, ": ECHO_PROBE_1300") != NULL : bytes == 0;
	printf("%s: %zu display bytes, %s\n", use_socket ? "socket editor" : "plain pipe", bytes, pass ? "PASS" : "FAIL");
	return pass;
}

int
main(void)
{
	int pipe_ok = check_input(0);
	int socket_ok = check_input(1);
	return !(pipe_ok && socket_ok);
}
