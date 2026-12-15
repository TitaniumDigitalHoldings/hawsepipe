/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vsock-telemetry: the demo's QNX program. A periodic real-time thread samples
 * a (simulated) machine at a fixed rate; a sender streams every sample to the
 * host over one vsock SEQPACKET connection, one sample per message, with no IP
 * network in the VM at all.
 *
 * Nothing is lost when the host side restarts: the host acknowledges what it
 * has stored ("ACK <seq>" messages on the same connection), the guest keeps
 * every unacknowledged sample, and after a reconnect it sends again from the
 * first one the host did not acknowledge. The host drops duplicates by
 * sequence number.
 *
 *   vsock-telemetry [-c cid] [-p port] [-r hz] [-P prio] [-n samples] [-q]
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <vsock/vm_sockets.h>

#define RING 65536u /* samples kept until acknowledged (over 10 minutes at 100 Hz) */

struct sample {
	uint64_t seq;
	uint64_t t_ns;
	int32_t late_us;  /* how late the periodic thread woke up */
	float rpm, temp_c, vib_g;
};

static struct sample ring[RING];
static uint64_t produced;          /* next seq to produce (seq starts at 1) */
static uint64_t acked;             /* highest seq the host stored */
static uint64_t sent_next = 1;     /* next seq to send on this connection */
static uint64_t reconnects, dropped_full, sends;
static int32_t late_max_us, late_last_us;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static unsigned cid = VMADDR_CID_HOST, port = 5000, hz = 100, prio = 40;
static uint64_t limit;
static int quiet;
static volatile int conn_fd = -1;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The periodic real-time thread: absolute deadlines, so no drift. */
static void *producer(void *arg)
{
	struct timespec next;
	uint64_t period = 1000000000ull / hz;
	(void)arg;
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;) {
		uint64_t t, due;
		struct sample s;
		double ph;
		next.tv_nsec += (long)period;
		while (next.tv_nsec >= 1000000000L) {
			next.tv_nsec -= 1000000000L;
			next.tv_sec++;
		}
		while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
			;
		t = now_ns();
		due = (uint64_t)next.tv_sec * 1000000000ull + (uint64_t)next.tv_nsec;
		pthread_mutex_lock(&mu);
		if (limit && produced >= limit) {
			pthread_mutex_unlock(&mu);
			continue;
		}
		if (produced - acked >= RING) {
			dropped_full++; /* the host has been away too long: oldest kept */
			pthread_mutex_unlock(&mu);
			continue;
		}
		s.seq = ++produced;
		s.t_ns = t;
		s.late_us = (int32_t)((t - due) / 1000);
		ph = (double)s.seq / hz;
		s.rpm = (float)(1500.0 + 400.0 * sin(ph * 0.7) + 30.0 * sin(ph * 9.0));
		s.temp_c = (float)(82.0 + 6.0 * sin(ph * 0.05));
		s.vib_g = (float)(0.20 + 0.05 * sin(ph * 13.0) * sin(ph * 0.3));
		late_last_us = s.late_us;
		if (s.late_us > late_max_us)
			late_max_us = s.late_us;
		ring[s.seq % RING] = s;
		pthread_cond_signal(&cv);
		pthread_mutex_unlock(&mu);
	}
	return NULL;
}

/* Reads "ACK <seq>" messages from the host. */
static void *ack_reader(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char buf[128];
	ssize_t n;
	while ((n = recv(fd, buf, sizeof(buf) - 1, 0)) > 0) {
		uint64_t a;
		buf[n] = 0;
		if (sscanf(buf, "ACK %llu", (unsigned long long *)&a) == 1) {
			pthread_mutex_lock(&mu);
			if (a > acked && a <= produced)
				acked = a;
			pthread_mutex_unlock(&mu);
		}
	}
	/* end of stream or error: wake the sender so it reconnects */
	pthread_mutex_lock(&mu);
	if (conn_fd == fd)
		shutdown(fd, SHUT_RDWR);
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
	return NULL;
}

static int connect_host(void)
{
	struct sockaddr_vm a;
	int fd = socket(AF_VSOCK, SOCK_SEQPACKET, 0);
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

static void *status(void *arg)
{
	(void)arg;
	for (;;) {
		sleep(1);
		if (quiet)
			continue;
		pthread_mutex_lock(&mu);
		printf("telemetry: produced %llu, acked by host %llu, waiting %llu, reconnects %llu, "
		       "wake-up late %d us (max %d us)%s\n",
		       (unsigned long long)produced, (unsigned long long)acked,
		       (unsigned long long)(produced - acked), (unsigned long long)reconnects, late_last_us, late_max_us,
		       conn_fd < 0 ? "  [host away, buffering]" : "");
		pthread_mutex_unlock(&mu);
		fflush(stdout);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t tp, ts, tr;
	pthread_attr_t a;
	struct sched_param sp;
	int opt, backoff_ms = 100;
	struct utsname u;

	while ((opt = getopt(argc, argv, "c:p:r:P:n:q")) != -1) {
		switch (opt) {
		case 'c': cid = (unsigned)atoi(optarg); break;
		case 'p': port = (unsigned)atoi(optarg); break;
		case 'r': hz = (unsigned)atoi(optarg); break;
		case 'P': prio = (unsigned)atoi(optarg); break;
		case 'n': limit = strtoull(optarg, NULL, 0); break;
		case 'q': quiet = 1; break;
		default:
			fprintf(stderr, "usage: vsock-telemetry [-c cid] [-p port] [-r hz] [-P prio] [-n samples] [-q]\n");
			return 2;
		}
	}
	if (hz == 0 || hz > 10000)
		hz = 100;
	signal(SIGPIPE, SIG_IGN);
	uname(&u);
	printf("telemetry: %s %s on %s, %u Hz at priority %u, to vsock CID %u port %u (SEQPACKET)\n", u.sysname,
	       u.release, u.machine, hz, prio, cid, port);
	fflush(stdout);

	pthread_attr_init(&a);
	pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
	pthread_attr_setschedpolicy(&a, SCHED_FIFO);
	memset(&sp, 0, sizeof(sp));
	sp.sched_priority = (int)prio;
	pthread_attr_setschedparam(&a, &sp);
	if (pthread_create(&tp, &a, producer, NULL) != 0)
		pthread_create(&tp, NULL, producer, NULL);
	pthread_create(&ts, NULL, status, NULL);

	for (;;) {
		int fd = connect_host();
		if (fd < 0) {
			usleep((useconds_t)backoff_ms * 1000);
			if (backoff_ms < 1000)
				backoff_ms *= 2;
			continue;
		}
		backoff_ms = 100;
		pthread_mutex_lock(&mu);
		conn_fd = fd;
		sent_next = acked + 1; /* resend whatever the host did not store */
		if (sends)
			reconnects++;
		pthread_mutex_unlock(&mu);
		printf("telemetry: connected to host, sending from sample %llu\n", (unsigned long long)sent_next);
		fflush(stdout);
		pthread_create(&tr, NULL, ack_reader, (void *)(intptr_t)fd);
		for (;;) {
			char msg[192];
			struct sample s;
			int len;
			pthread_mutex_lock(&mu);
			while (sent_next > produced && conn_fd == fd) {
				struct timespec dl;
				clock_gettime(CLOCK_REALTIME, &dl);
				dl.tv_nsec += 200000000L;
				if (dl.tv_nsec >= 1000000000L)
					dl.tv_nsec -= 1000000000L, dl.tv_sec++;
				pthread_cond_timedwait(&cv, &mu, &dl);
				break;
			}
			if (sent_next > produced) {
				pthread_mutex_unlock(&mu);
				continue;
			}
			s = ring[sent_next % RING];
			pthread_mutex_unlock(&mu);
			len = snprintf(msg, sizeof(msg),
			               "{\"seq\":%llu,\"t_ns\":%llu,\"late_us\":%d,\"rpm\":%.1f,\"temp_c\":%.2f,\"vib_g\":%.3f}",
			               (unsigned long long)s.seq, (unsigned long long)s.t_ns, s.late_us, s.rpm, s.temp_c,
			               s.vib_g);
			if (send(fd, msg, (size_t)len, 0) != len) {
				printf("telemetry: connection lost (%s); buffering and reconnecting\n", strerror(errno));
				fflush(stdout);
				break;
			}
			sends++;
			pthread_mutex_lock(&mu);
			sent_next++;
			pthread_mutex_unlock(&mu);
		}
		pthread_mutex_lock(&mu);
		conn_fd = -1;
		pthread_mutex_unlock(&mu);
		shutdown(fd, SHUT_RDWR);
		pthread_join(tr, NULL);
		close(fd);
	}
}
