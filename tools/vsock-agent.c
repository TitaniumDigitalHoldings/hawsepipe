/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vsock-agent: lets the host run commands and move files in a QNX VM that has
 * no network, over one vsock port (default 5001). One request per connection:
 *
 *   RUN <command>\n            output streams back; the last bytes are
 *                              "\x1e" "exit=<status>\n"
 *   PUT <path> <size> <mode>\n  then <size> bytes; answer "OK\n" or "ERR <why>\n"
 *   GET <path>\n               answer "<size>\n" then the bytes, or "ERR <why>\n"
 *   PING\n                     answer "PONG <cid>\n"
 *   SHELL\n                    an interactive sh, its input and output on the
 *                              connection (no terminal: the host's provides
 *                              echo and line editing)
 *
 * Who may listen on the port is up to the security policy (vsockd -p): on the
 * secure image only the agent's type may.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <vsock/vm_sockets.h>

extern char **environ;

static int read_line(int fd, char *buf, size_t max)
{
	size_t n = 0;
	while (n + 1 < max) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r <= 0)
			return -1;
		if (c == '\n')
			break;
		buf[n++] = c;
	}
	buf[n] = 0;
	return (int)n;
}

static int write_all(int fd, const void *p, size_t n)
{
	const char *c = p;
	while (n > 0) {
		ssize_t w = write(fd, c, n);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return -1;
		}
		c += w;
		n -= (size_t)w;
	}
	return 0;
}

static void say(int fd, const char *fmt, const char *arg)
{
	char b[512];
	snprintf(b, sizeof(b), fmt, arg);
	write_all(fd, b, strlen(b));
}

static void do_run(int c, const char *cmd)
{
	posix_spawn_file_actions_t fa;
	pid_t pid;
	int status = 0, r;
	char trailer[64];
	char *argv[] = {"sh", "-c", (char *)cmd, NULL};
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, c, 1);
	posix_spawn_file_actions_adddup2(&fa, c, 2);
	r = posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (r != 0) {
		snprintf(trailer, sizeof(trailer), "spawn: %s\n\x1e" "exit=127\n", strerror(r));
		write_all(c, trailer, strlen(trailer));
		return;
	}
	while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
		;
	snprintf(trailer, sizeof(trailer), "\x1e" "exit=%d\n",
	         WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0));
	write_all(c, trailer, strlen(trailer));
}

static void do_put(int c, char *args)
{
	char *path = strtok(args, " "), *sz = strtok(NULL, " "), *md = strtok(NULL, " ");
	long size, left;
	int fd;
	char buf[65536];
	if (!path || !sz) {
		say(c, "ERR usage: PUT path size [mode]\n", "");
		return;
	}
	size = atol(sz);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, md ? (mode_t)strtol(md, NULL, 8) : 0644);
	if (fd == -1) {
		say(c, "ERR %s\n", strerror(errno));
		return;
	}
	for (left = size; left > 0;) {
		ssize_t n = read(c, buf, left < (long)sizeof(buf) ? (size_t)left : sizeof(buf));
		if (n <= 0)
			break;
		if (write_all(fd, buf, (size_t)n) != 0)
			break;
		left -= n;
	}
	if (md)
		fchmod(fd, (mode_t)strtol(md, NULL, 8));
	close(fd);
	if (left != 0)
		say(c, "ERR short\n", "");
	else
		say(c, "OK\n", "");
}

static void do_get(int c, const char *path)
{
	struct stat st;
	char buf[65536];
	int fd = open(path, O_RDONLY);
	ssize_t n;
	if (fd == -1 || fstat(fd, &st) == -1) {
		say(c, "ERR %s\n", strerror(errno));
		if (fd != -1)
			close(fd);
		return;
	}
	snprintf(buf, sizeof(buf), "%lld\n", (long long)st.st_size);
	write_all(c, buf, strlen(buf));
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		if (write_all(c, buf, (size_t)n) != 0)
			break;
	close(fd);
}

static void do_shell(int c)
{
	posix_spawn_file_actions_t fa;
	pid_t pid;
	int status;
	char *argv[] = {"sh", "-i", NULL};
	char *envp[] = {"PS1=# ", "PATH=/system/bin:/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin", "HOME=/data",
	                "TERM=dumb", NULL};
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, c, 0);
	posix_spawn_file_actions_adddup2(&fa, c, 1);
	posix_spawn_file_actions_adddup2(&fa, c, 2);
	if (posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, envp) == 0)
		while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
			;
	posix_spawn_file_actions_destroy(&fa);
}

static void *serve(void *arg)
{
	int c = (int)(intptr_t)arg;
	char line[4096];
	if (read_line(c, line, sizeof(line)) >= 0) {
		if (strcmp(line, "SHELL") == 0) {
			do_shell(c);
		} else if (strncmp(line, "RUN ", 4) == 0) {
			do_run(c, line + 4);
		} else if (strncmp(line, "PUT ", 4) == 0) {
			do_put(c, line + 4);
		} else if (strncmp(line, "GET ", 4) == 0) {
			do_get(c, line + 4);
		} else if (strcmp(line, "PING") == 0) {
			uint32_t cid = 0;
			char b[64];
			vsock_local_cid(&cid);
			snprintf(b, sizeof(b), "PONG %u\n", cid);
			write_all(c, b, strlen(b));
		} else {
			say(c, "ERR unknown request\n", "");
		}
	}
	shutdown(c, SHUT_WR);
	close(c);
	return NULL;
}

int main(int argc, char **argv)
{
	unsigned port = 5001;
	struct sockaddr_vm a;
	int fd, opt;
	while ((opt = getopt(argc, argv, "p:")) != -1) {
		if (opt == 'p')
			port = (unsigned)strtoul(optarg, NULL, 0);
		else {
			fprintf(stderr, "usage: vsock-agent [-p port]\n");
			return 2;
		}
	}
	signal(SIGPIPE, SIG_IGN);
	for (;;) {
		fd = socket(AF_VSOCK, SOCK_STREAM, 0);
		if (fd < 0) {
			fprintf(stderr, "vsock-agent: socket: %s; retrying\n", strerror(errno));
			usleep(200000);
			continue;
		}
		memset(&a, 0, sizeof(a));
		a.svm_family = AF_VSOCK;
		a.svm_cid = VMADDR_CID_ANY;
		a.svm_port = port;
		if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 16) != 0) {
			fprintf(stderr, "vsock-agent: listen on port %u: %s; retrying\n", port, strerror(errno));
			close(fd);
			usleep(500000);
			continue;
		}
		fprintf(stderr, "vsock-agent: listening on vsock port %u\n", port);
		for (;;) {
			pthread_t t;
			int c = accept(fd, NULL, NULL);
			if (c < 0) {
				if (errno == EINTR || errno == ECONNABORTED || errno == ENOMEM)
					continue;
				/* vsockd went away (SLM restarts it): listen again */
				fprintf(stderr, "vsock-agent: accept: %s; listening again\n", strerror(errno));
				close(fd);
				usleep(200000);
				break;
			}
			if (pthread_create(&t, NULL, serve, (void *)(intptr_t)c) == 0)
				pthread_detach(t);
			else
				close(c);
		}
	}
}
