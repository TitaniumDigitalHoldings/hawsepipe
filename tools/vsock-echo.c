/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vsock-echo: an ordinary Linux vsock program. The same file builds on Linux
 * (gcc vsock-echo.c) and on QNX OS 8.0 (qcc -Iinclude/compat ... -lvsock -lsocket)
 * with no #ifdef: it only uses socket(AF_VSOCK, ...), struct sockaddr_vm and
 * the usual calls. That is the source-compatibility proof.
 *
 *   vsock-echo server PORT [stream|seqpacket]   echo every message back
 *   vsock-echo client CID PORT TEXT [stream|seqpacket]
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/vm_sockets.h>

static int sock_type(const char *s)
{
	return (s && strcmp(s, "seqpacket") == 0) ? SOCK_SEQPACKET : SOCK_STREAM;
}

static int server(unsigned port, int type)
{
	struct sockaddr_vm addr, peer;
	socklen_t plen;
	int fd = socket(AF_VSOCK, type, 0), c;
	char buf[65536];
	if (fd < 0) {
		perror("socket(AF_VSOCK)");
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.svm_family = AF_VSOCK;
	addr.svm_cid = VMADDR_CID_ANY;
	addr.svm_port = port;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
		perror("bind/listen");
		return 1;
	}
	printf("vsock-echo: listening on vsock port %u (%s)\n", port, type == SOCK_STREAM ? "stream" : "seqpacket");
	fflush(stdout);
	for (;;) {
		ssize_t n;
		plen = sizeof(peer);
		c = accept(fd, (struct sockaddr *)&peer, &plen);
		if (c < 0) {
			perror("accept");
			continue;
		}
		printf("vsock-echo: connection from CID %u port %u\n", peer.svm_cid, peer.svm_port);
		fflush(stdout);
		while ((n = recv(c, buf, sizeof(buf), 0)) > 0)
			if (send(c, buf, (size_t)n, 0) != n)
				break;
		close(c);
	}
}

static int client(unsigned cid, unsigned port, const char *text, int type)
{
	struct sockaddr_vm addr;
	int fd = socket(AF_VSOCK, type, 0);
	char buf[65536];
	ssize_t n;
	if (fd < 0) {
		perror("socket(AF_VSOCK)");
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.svm_family = AF_VSOCK;
	addr.svm_cid = cid;
	addr.svm_port = port;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "connect to CID %u port %u: %s\n", cid, port, strerror(errno));
		return 1;
	}
	if (send(fd, text, strlen(text), 0) < 0) {
		perror("send");
		return 1;
	}
	n = recv(fd, buf, sizeof(buf) - 1, 0);
	if (n < 0) {
		perror("recv");
		return 1;
	}
	buf[n] = 0;
	printf("%s\n", buf);
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "server") == 0)
		return server((unsigned)strtoul(argv[2], NULL, 0), sock_type(argc > 3 ? argv[3] : NULL));
	if (argc >= 5 && strcmp(argv[1], "client") == 0)
		return client((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0), argv[4],
		              sock_type(argc > 5 ? argv[5] : NULL));
	fprintf(stderr, "usage: vsock-echo server PORT [stream|seqpacket]\n"
	                "       vsock-echo client CID PORT TEXT [stream|seqpacket]\n");
	return 2;
}
