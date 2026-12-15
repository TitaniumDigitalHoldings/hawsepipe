/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vsock-bench: the QNX side of the measurements. The same tiny protocol runs
 * over vsock (stream and seqpacket) and over TCP on virtio-net, so the host
 * tool compares like with like.
 *
 *   vsock-bench serve [-p prio] [-v port] [-t tcpport]
 *       vsock stream on port (default 5100), vsock seqpacket on port+1,
 *       TCP on tcpport (default 5100; 0 = off). Server threads run at prio
 *       (SCHED_FIFO) if given. First byte of each connection picks the mode:
 *         'E' echo until end of stream     'S' sink, then answer the byte count
 *         'G' + 8-byte little-endian N: send N bytes, then close
 *       On the seqpacket port every message is echoed.
 *   vsock-bench send CID PORT BYTES          guest -> host throughput (host sink)
 *   vsock-bench ping CID PORT COUNT SIZE     guest-initiated round trips
 *   vsock-bench hog THREADS PRIO SECONDS     CPU load: spinning threads
 */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <vsock/vm_sockets.h>

static int g_prio;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int write_all(int fd, const void *p, size_t n)
{
	const char *c = p;
	while (n) {
		ssize_t w = write(fd, c, n);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return -1;
		}
		c += w, n -= (size_t)w;
	}
	return 0;
}

static int read_all(int fd, void *p, size_t n)
{
	char *c = p;
	while (n) {
		ssize_t r = read(fd, c, n);
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return -1;
		}
		c += r, n -= (size_t)r;
	}
	return 0;
}

static int g_policy = SCHED_FIFO;

static void set_prio(pthread_attr_t *a)
{
	struct sched_param sp;
	if (!g_prio)
		return;
	pthread_attr_setinheritsched(a, PTHREAD_EXPLICIT_SCHED);
	pthread_attr_setschedpolicy(a, g_policy);
	memset(&sp, 0, sizeof(sp));
	sp.sched_priority = g_prio;
	pthread_attr_setschedparam(a, &sp);
}

static void *conn_thread(void *arg)
{
	int c = (int)(intptr_t)arg;
	static __thread char buf[65536];
	char mode;
	if (read_all(c, &mode, 1) != 0)
		goto out;
	if (mode == 'E') {
		ssize_t n;
		while ((n = read(c, buf, sizeof(buf))) > 0)
			if (write_all(c, buf, (size_t)n) != 0)
				break;
	} else if (mode == 'S') {
		uint64_t total = 0;
		ssize_t n;
		while ((n = read(c, buf, sizeof(buf))) > 0)
			total += (uint64_t)n;
		write_all(c, &total, sizeof(total));
	} else if (mode == 'G') {
		uint64_t want;
		if (read_all(c, &want, sizeof(want)) == 0) {
			memset(buf, 0xa5, sizeof(buf));
			while (want) {
				size_t n = want < sizeof(buf) ? (size_t)want : sizeof(buf);
				if (write_all(c, buf, n) != 0)
					break;
				want -= n;
			}
		}
	}
out:
	close(c);
	return NULL;
}

static void *seq_thread(void *arg)
{
	int c = (int)(intptr_t)arg;
	static __thread char buf[65536];
	ssize_t n;
	while ((n = recv(c, buf, sizeof(buf), 0)) >= 0) {
		if (send(c, buf, (size_t)n, 0) != n)
			break;
		if (n == 0 && 0)
			break;
	}
	close(c);
	return NULL;
}

struct lst {
	int fd;
	int seq;
	const char *what;
	unsigned port;
};

static int vs_listen(unsigned port, int type);
static int tcp_listen(unsigned port);

static void *accept_thread(void *arg)
{
	struct lst *l = arg;
	for (;;) {
		pthread_t t;
		pthread_attr_t a;
		int c = accept(l->fd, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "vsock-bench: accept (%s): %s\n", l->what, strerror(errno));
			/* the driver went away (SLM restarts it): listen again */
			close(l->fd);
			do {
				usleep(200000);
				l->fd = strcmp(l->what, "tcp") == 0 ? tcp_listen(l->port)
				                                     : vs_listen(l->port, l->seq ? SOCK_SEQPACKET : SOCK_STREAM);
			} while (l->fd < 0);
			fprintf(stderr, "vsock-bench: listening again on %s port %u\n", l->what, l->port);
			continue;
		}
		if (!l->seq && strcmp(l->what, "tcp") == 0) {
			int one = 1;
			setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		}
		pthread_attr_init(&a);
		set_prio(&a);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&t, &a, l->seq ? seq_thread : conn_thread, (void *)(intptr_t)c) != 0)
			close(c);
		pthread_attr_destroy(&a);
	}
	return NULL;
}

static int vs_listen(unsigned port, int type)
{
	struct sockaddr_vm a;
	int fd = socket(AF_VSOCK, type, 0);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.svm_family = AF_VSOCK;
	a.svm_cid = VMADDR_CID_ANY;
	a.svm_port = port;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 32) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int tcp_listen(unsigned port)
{
	struct sockaddr_in a;
	int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 32) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int serve(int argc, char **argv)
{
	unsigned vport = 5100, tport = 5100;
	int opt, n = 0, i;
	struct lst l[3];
	pthread_t t[3];
	optind = 2;
	while ((opt = getopt(argc, argv, "p:v:t:")) != -1) {
		if (opt == 'p')
			g_prio = atoi(optarg);
		else if (opt == 'v')
			vport = (unsigned)atoi(optarg);
		else if (opt == 't')
			tport = (unsigned)atoi(optarg);
	}
	if ((l[n].fd = vs_listen(vport, SOCK_STREAM)) >= 0)
		l[n].seq = 0, l[n].what = "vsock stream", l[n].port = vport, n++;
	else
		fprintf(stderr, "vsock-bench: vsock stream port %u: %s\n", vport, strerror(errno));
	if ((l[n].fd = vs_listen(vport + 1, SOCK_SEQPACKET)) >= 0)
		l[n].seq = 1, l[n].what = "vsock seqpacket", l[n].port = vport + 1, n++;
	else
		fprintf(stderr, "vsock-bench: vsock seqpacket port %u: %s\n", vport + 1, strerror(errno));
	if (tport && (l[n].fd = tcp_listen(tport)) >= 0)
		l[n].seq = 0, l[n].what = "tcp", l[n].port = tport, n++;
	else if (tport)
		fprintf(stderr, "vsock-bench: tcp port %u: %s (no network?)\n", tport, strerror(errno));
	if (n == 0)
		return 1;
	printf("vsock-bench: serving vsock %u (stream), %u (seqpacket)%s, tcp %u; thread priority %d\n", vport,
	       vport + 1, "", tport, g_prio);
	fflush(stdout);
	for (i = 0; i < n; i++)
		pthread_create(&t[i], NULL, accept_thread, &l[i]);
	for (i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	return 0;
}

static int vs_connect_to(unsigned cid, unsigned port, int type)
{
	struct sockaddr_vm a;
	int fd = socket(AF_VSOCK, type, 0);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.svm_family = AF_VSOCK;
	a.svm_cid = cid;
	a.svm_port = port;
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static int ping(unsigned cid, unsigned port, unsigned count, unsigned size)
{
	uint64_t *lat = calloc(count, sizeof(*lat));
	char *buf = calloc(1, size + 1);
	char m = 'E';
	unsigned i;
	int fd = vs_connect_to(cid, port, SOCK_STREAM);
	if (fd < 0 || !lat || !buf) {
		fprintf(stderr, "vsock-bench ping: %s\n", strerror(errno));
		return 1;
	}
	write_all(fd, &m, 1);
	for (i = 0; i < count; i++) {
		uint64_t t0 = now_ns();
		if (write_all(fd, buf, size) != 0 || read_all(fd, buf, size) != 0) {
			fprintf(stderr, "vsock-bench ping: %s after %u\n", strerror(errno), i);
			return 1;
		}
		lat[i] = now_ns() - t0;
	}
	close(fd);
	qsort(lat, count, sizeof(*lat), cmp_u64);
	printf("guest->host round trip, %u x %u bytes: p50 %.1f us, p99 %.1f us, p99.9 %.1f us, max %.1f us\n", count,
	       size, lat[count / 2] / 1e3, lat[(count * 99) / 100] / 1e3, lat[(count * 999) / 1000] / 1e3,
	       lat[count - 1] / 1e3);
	return 0;
}

static int send_bytes(unsigned cid, unsigned port, uint64_t bytes)
{
	static char buf[65536];
	char m = 'S';
	uint64_t left = bytes, got = 0, t0, t1;
	int fd = vs_connect_to(cid, port, SOCK_STREAM);
	if (fd < 0) {
		fprintf(stderr, "vsock-bench send: %s\n", strerror(errno));
		return 1;
	}
	memset(buf, 0x3c, sizeof(buf));
	t0 = now_ns();
	write_all(fd, &m, 1);
	while (left) {
		size_t n = left < sizeof(buf) ? (size_t)left : sizeof(buf);
		if (write_all(fd, buf, n) != 0) {
			fprintf(stderr, "vsock-bench send: %s\n", strerror(errno));
			return 1;
		}
		left -= n;
	}
	shutdown(fd, SHUT_WR);
	if (read_all(fd, &got, sizeof(got)) != 0) {
		fprintf(stderr, "vsock-bench send: no byte count back: %s\n", strerror(errno));
		return 1;
	}
	t1 = now_ns();
	close(fd);
	printf("guest->host %llu bytes, host counted %llu, %.1f MiB/s\n", (unsigned long long)bytes,
	       (unsigned long long)got, (double)bytes / (1024.0 * 1024.0) / ((t1 - t0) / 1e9));
	return got == bytes ? 0 : 1;
}

static volatile int hog_stop;
static void *hog(void *arg)
{
	volatile uint64_t x = 0;
	(void)arg;
	while (!hog_stop)
		x++;
	return NULL;
}

static int hogs(int n, int prio, int seconds)
{
	pthread_t t[64];
	pthread_attr_t a;
	int i;
	if (n > 64)
		n = 64;
	g_prio = prio;
	g_policy = SCHED_RR; /* round robin: load that shares the CPU with its own priority */
	pthread_attr_init(&a);
	set_prio(&a);
	for (i = 0; i < n; i++)
		pthread_create(&t[i], &a, hog, NULL);
	printf("vsock-bench: %d spinning threads, round robin at priority %d, for %d s\n", n, prio, seconds);
	fflush(stdout);
	sleep((unsigned)seconds);
	hog_stop = 1;
	for (i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "serve") == 0)
		return serve(argc, argv);
	if (argc >= 6 && strcmp(argv[1], "ping") == 0)
		return ping((unsigned)atoi(argv[2]), (unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]),
		            (unsigned)atoi(argv[5]));
	if (argc >= 5 && strcmp(argv[1], "send") == 0)
		return send_bytes((unsigned)atoi(argv[2]), (unsigned)atoi(argv[3]), strtoull(argv[4], NULL, 0));
	if (argc >= 5 && strcmp(argv[1], "hog") == 0)
		return hogs(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
	fprintf(stderr, "usage: vsock-bench serve [-p prio] [-v port] [-t tcpport]\n"
	                "       vsock-bench send CID PORT BYTES\n"
	                "       vsock-bench ping CID PORT COUNT SIZE\n"
	                "       vsock-bench hog THREADS PRIO SECONDS\n");
	return 2;
}
