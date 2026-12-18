/* aliplay: the client of aliplayerd.  Sends one request (the argv words, joined) and prints the replies: every
   line up to the "ok " / "err " reply (asynchronous "event " lines are printed as they come).  Exit 0 on ok.
   A daemon that does not answer within REPLY_TIMEOUT seconds (env ALIPLAY_TIMEOUT overrides) is an error, exit 3:
   a stuck daemon must not hang the shell that asked. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "proto.h"

#define REPLY_TIMEOUT	5

int main(int argc, char **argv)
{
	struct timeval tmo = { .tv_sec = REPLY_TIMEOUT };
	const char *env = getenv("ALIPLAY_TIMEOUT");
	char req[ALIPLAY_LINE_MAX];
	char in[4096];
	size_t len = 0;
	struct sockaddr_un a;
	int fd, got = 0, ok = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: %s open PATH | play | pause | stop | status\n", argv[0]);
		return 2;
	}
	req[0] = 0;
	for (int i = 1; i < argc; i++) {
		if (strlen(req) + strlen(argv[i]) + 2 > sizeof(req) - 1) {
			fprintf(stderr, "aliplay: request too long\n");
			return 2;
		}
		if (i > 1)
			strcat(req, " ");
		strcat(req, argv[i]);
	}
	strcat(req, "\n");

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) { perror("aliplay: socket"); return 1; }
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", ALIPLAY_SOCK);
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		perror("aliplay: " ALIPLAY_SOCK);
		close(fd);
		return 1;
	}
	if (env && atoi(env) > 0)
		tmo.tv_sec = atoi(env);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof(tmo));
	if (write(fd, req, strlen(req)) < 0) { perror("aliplay: write"); close(fd); return 1; }

	while (!got) {
		ssize_t r = read(fd, in + len, sizeof(in) - 1 - len);

		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			fprintf(stderr, "aliplay: no reply from aliplayerd in %ld s\n", (long)tmo.tv_sec);
			close(fd);
			return 3;
		}
		if (r <= 0)
			break;
		len += (size_t)r;
		for (;;) {
			char *nl = memchr(in, '\n', len);
			size_t n;

			if (!nl)
				break;
			n = (size_t)(nl - in);
			fwrite(in, 1, n + 1, stdout);
			if (!strncmp(in, "ok ", 3) || !strcmp(in, "ok")) { got = 1; ok = 1; }
			else if (!strncmp(in, "err ", 4) || !strcmp(in, "err")) got = 1;
			memmove(in, nl + 1, len - n - 1);
			len -= n + 1;
			if (got)
				break;
		}
	}
	close(fd);
	return ok ? 0 : 1;
}
