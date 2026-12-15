/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libvsock: AF_VSOCK sockets for QNX OS 8.0 programs.
 *
 * io-sock in QNX OS 8.0 has no vsock family, so this library gives the socket
 * calls one: socket(AF_VSOCK, ...), bind, connect, listen, accept, send, recv,
 * sendmsg, recvmsg, getsockname, getpeername, getsockopt, setsockopt and
 * shutdown work on vsock sockets, and pass every other socket through to
 * libsocket untouched. A vsock socket is an open of /dev/vsock (the vsockd
 * resource manager), so read(), write(), poll(), select(), fcntl() and close()
 * need nothing from here.
 *
 * Two ways to use it:
 *   - link with -lvsock (before -lsocket): source written for Linux vsock
 *     compiles and runs unchanged;
 *   - LD_PRELOAD=libvsock.so: unmodified binaries. With VSOCK_CONNECT and
 *     VSOCK_LISTEN set, even a program that only knows TCP is moved onto
 *     vsock (address mapping, below).
 *
 * Address mapping, for programs that only know TCP:
 *   VSOCK_CONNECT="10.0.2.2:8000=2:8000,*:443=2:8443"
 *       connect() to the IPv4 address and port on the left goes to the vsock
 *       CID and port on the right;
 *   VSOCK_LISTEN="2222=22"
 *       bind() to TCP port 2222 (any address) listens on vsock port 22.
 *   The program keeps seeing AF_INET addresses in getsockname()/getpeername().
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <devctl.h>

#include "../../include/vsock/vm_sockets.h"

#define MAXFD 4096

/* What we know about each descriptor number. */
enum { K_UNKNOWN = 0, K_VSOCK = 1 };
struct fdinfo {
	uint8_t kind;
	uint8_t mapped;                  /* a TCP program's socket moved onto vsock */
	struct sockaddr_in in_local, in_peer;
};
static struct fdinfo fds[MAXFD];
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

/* ---------------- the real calls ---------------- */

#define REAL(ret, name, args)                                                     \
	static ret(*real_##name) args;                                             \
	static ret(*get_##name(void)) args                                         \
	{                                                                          \
		if (!real_##name)                                                  \
			real_##name = (ret(*) args)dlsym(RTLD_NEXT, #name);        \
		return real_##name;                                                \
	}

REAL(int, socket, (int, int, int))
REAL(int, bind, (int, const struct sockaddr *, socklen_t))
REAL(int, connect, (int, const struct sockaddr *, socklen_t))
REAL(int, listen, (int, int))
REAL(int, accept, (int, struct sockaddr *, socklen_t *))
REAL(int, accept4, (int, struct sockaddr *, socklen_t *, int))
REAL(int, getsockname, (int, struct sockaddr *, socklen_t *))
REAL(int, getpeername, (int, struct sockaddr *, socklen_t *))
REAL(int, getsockopt, (int, int, int, void *, socklen_t *))
REAL(int, setsockopt, (int, int, int, const void *, socklen_t))
REAL(int, shutdown, (int, int))
REAL(ssize_t, send, (int, const void *, size_t, int))
REAL(ssize_t, recv, (int, void *, size_t, int))
REAL(ssize_t, sendto, (int, const void *, size_t, int, const struct sockaddr *, socklen_t))
REAL(ssize_t, recvfrom, (int, void *, size_t, int, struct sockaddr *, socklen_t *))
REAL(ssize_t, sendmsg, (int, const struct msghdr *, int))
REAL(ssize_t, recvmsg, (int, struct msghdr *, int))
REAL(int, close, (int))

/* ---------------- descriptor bookkeeping ---------------- */

static int dc(int fd, int cmd, void *data, size_t n)
{
	int r = devctl(fd, cmd, data, n, NULL);
	if (r != EOK) {
		errno = r;
		return -1;
	}
	return 0;
}

int vsock_is_vsock(int fd)
{
	uint32_t magic = 0;
	if (fd < 0)
		return 0;
	if (devctl(fd, VSOCK_DCMD_IDENT, &magic, sizeof(magic), NULL) != EOK)
		return 0;
	return magic == VSOCK_IDENT_MAGIC;
}

static void mark(int fd)
{
	if (fd >= 0 && fd < MAXFD) {
		pthread_mutex_lock(&lk);
		memset(&fds[fd], 0, sizeof(fds[fd]));
		fds[fd].kind = K_VSOCK;
		pthread_mutex_unlock(&lk);
	}
}

static void unmark(int fd)
{
	if (fd >= 0 && fd < MAXFD) {
		pthread_mutex_lock(&lk);
		memset(&fds[fd], 0, sizeof(fds[fd]));
		pthread_mutex_unlock(&lk);
	}
}

/*
 * Is this descriptor a vsock socket? Marked ones are; a marked number that
 * was reused for something else is caught by the probe. A vsock descriptor
 * inherited across exec (not marked here) is found when the real call fails.
 */
static int is_vs(int fd)
{
	if (fd < 0 || fd >= MAXFD)
		return 0;
	return fds[fd].kind == K_VSOCK;
}

static int recheck(int fd, int err)
{
	if (err != ENOTSOCK && err != ENOSYS && err != ENOTTY && err != EOPNOTSUPP && err != EBADF &&
	    err != EINVAL)
		return 0;
	if (!vsock_is_vsock(fd))
		return 0;
	mark(fd);
	return 1;
}

/* ---------------- native calls ---------------- */

int vsock_socket(int type)
{
	int fd, flags = O_RDWR, t = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
	int32_t t32 = t;
	if (type & SOCK_NONBLOCK)
		flags |= O_NONBLOCK;
	if (type & SOCK_CLOEXEC)
		flags |= O_CLOEXEC;
	fd = open("/dev/vsock", flags);
	if (fd == -1) {
		if (errno == ENOENT)
			errno = EAFNOSUPPORT; /* no vsockd running */
		return -1;
	}
	if (dc(fd, VSOCK_DCMD_SOCKET, &t32, sizeof(t32)) != 0) {
		int e = errno;
		get_close()(fd);
		errno = e;
		return -1;
	}
	mark(fd);
	return fd;
}

int vsock_bind(int fd, uint32_t cid, uint32_t port)
{
	struct vsock_dcmd_addr a = {cid, port};
	return dc(fd, VSOCK_DCMD_BIND, &a, sizeof(a));
}

int vsock_connect(int fd, uint32_t cid, uint32_t port)
{
	struct vsock_dcmd_addr a = {cid, port};
	return dc(fd, VSOCK_DCMD_CONNECT, &a, sizeof(a));
}

int vsock_listen(int fd, int backlog)
{
	int32_t b = backlog;
	return dc(fd, VSOCK_DCMD_LISTEN, &b, sizeof(b));
}

static int accept_flags(int fd, struct sockaddr_vm *peer, int flags)
{
	struct vsock_dcmd_accept acc;
	int nfd, oflags = O_RDWR;
	memset(&acc, 0, sizeof(acc));
	if (dc(fd, VSOCK_DCMD_ACCEPT, &acc, sizeof(acc)) != 0)
		return -1;
	if (flags & SOCK_NONBLOCK)
		oflags |= O_NONBLOCK;
	if (flags & SOCK_CLOEXEC)
		oflags |= O_CLOEXEC;
	nfd = open("/dev/vsock", oflags);
	if (nfd == -1)
		return -1;
	if (dc(nfd, VSOCK_DCMD_ADOPT, &acc.token, sizeof(acc.token)) != 0) {
		int e = errno;
		get_close()(nfd);
		errno = e;
		return -1;
	}
	mark(nfd);
	if (peer) {
		memset(peer, 0, sizeof(*peer));
		peer->svm_len = sizeof(*peer);
		peer->svm_family = AF_VSOCK;
		peer->svm_cid = acc.peer.cid;
		peer->svm_port = acc.peer.port;
	}
	return nfd;
}

int vsock_accept(int fd, struct sockaddr_vm *peer)
{
	return accept_flags(fd, peer, 0);
}

int vsock_local_cid(uint32_t *cid)
{
	int fd = open("/dev/vsock", O_RDWR), r;
	if (fd == -1)
		return -1;
	r = dc(fd, IOCTL_VM_SOCKETS_GET_LOCAL_CID, cid, sizeof(*cid));
	get_close()(fd);
	return r;
}

static int names(int fd, struct vsock_dcmd_names *n)
{
	memset(n, 0, sizeof(*n));
	return dc(fd, VSOCK_DCMD_NAMES, n, sizeof(*n));
}

static void put_addr(const void *src, socklen_t srclen, struct sockaddr *addr, socklen_t *alen)
{
	if (!addr || !alen)
		return;
	memcpy(addr, src, *alen < srclen ? *alen : srclen);
	*alen = srclen;
}

static void vm_addr(struct sockaddr_vm *a, uint32_t cid, uint32_t port)
{
	memset(a, 0, sizeof(*a));
	a->svm_len = sizeof(*a);
	a->svm_family = AF_VSOCK;
	a->svm_cid = cid;
	a->svm_port = port;
}

/* ---------------- data ---------------- */

static ssize_t vs_sendv(int fd, const struct iovec *iov, int iovcnt, int flags)
{
	struct vsock_msg_hdr h;
	struct vsock_msg_reply rep;
	iov_t siov[17], riov[1];
	size_t total = 0;
	int i;
	if (iovcnt > 16) {
		errno = EMSGSIZE;
		return -1;
	}
	memset(&h, 0, sizeof(h));
	h.io.type = _IO_MSG;
	h.io.combine_len = sizeof(h);
	h.io.mgrid = VSOCK_MSG_MGRID;
	h.io.subtype = VSOCK_MSG_SEND;
	h.flags = (uint32_t)flags;
	SETIOV(&siov[0], &h, sizeof(h));
	for (i = 0; i < iovcnt; i++) {
		SETIOV(&siov[i + 1], iov[i].iov_base, iov[i].iov_len);
		total += iov[i].iov_len;
	}
	h.len = (uint32_t)total;
	SETIOV(&riov[0], &rep, sizeof(rep));
	if (MsgSendv(fd, siov, iovcnt + 1, riov, 1) == -1)
		return -1;
	return rep.len;
}

static ssize_t vs_recvv(int fd, const struct iovec *iov, int iovcnt, int flags, int *out_flags)
{
	struct vsock_msg_hdr h;
	struct vsock_msg_reply rep;
	iov_t siov[1], riov[17];
	size_t total = 0;
	int i;
	if (iovcnt > 16) {
		errno = EMSGSIZE;
		return -1;
	}
	memset(&h, 0, sizeof(h));
	memset(&rep, 0, sizeof(rep));
	h.io.type = _IO_MSG;
	h.io.combine_len = sizeof(h);
	h.io.mgrid = VSOCK_MSG_MGRID;
	h.io.subtype = VSOCK_MSG_RECV;
	h.flags = (uint32_t)flags;
	SETIOV(&siov[0], &h, sizeof(h));
	SETIOV(&riov[0], &rep, sizeof(rep));
	for (i = 0; i < iovcnt; i++) {
		SETIOV(&riov[i + 1], iov[i].iov_base, iov[i].iov_len);
		total += iov[i].iov_len;
	}
	h.len = (uint32_t)total;
	if (MsgSendv(fd, siov, 1, riov, iovcnt + 1) == -1)
		return -1;
	if (out_flags)
		*out_flags = (int)rep.flags;
	/* Linux: with MSG_TRUNC, a SEQPACKET recv returns the whole length */
	if ((flags & MSG_TRUNC) && (rep.flags & MSG_TRUNC))
		return rep.full_len;
	return rep.len;
}

/* ---------------- address mapping for TCP-only programs ---------------- */

struct map {
	uint32_t ip;   /* network order; INADDR_ANY = any */
	uint16_t port; /* host order */
	uint32_t cid, vport;
	int any_ip;
};

static int parse_map(const char *env, struct map *m, int max, int listen)
{
	const char *s = getenv(env);
	int n = 0;
	char buf[512], *save = NULL, *tok;
	if (!s)
		return 0;
	strncpy(buf, s, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = 0;
	for (tok = strtok_r(buf, ",", &save); tok && n < max; tok = strtok_r(NULL, ",", &save)) {
		char *eq = strchr(tok, '='), *colon;
		if (!eq)
			continue;
		*eq = 0;
		memset(&m[n], 0, sizeof(m[n]));
		if (listen) {
			m[n].port = (uint16_t)atoi(tok);
			m[n].any_ip = 1;
			m[n].cid = VMADDR_CID_ANY;
			m[n].vport = (uint32_t)strtoul(eq + 1, NULL, 0);
		} else {
			colon = strrchr(tok, ':');
			if (!colon)
				continue;
			*colon = 0;
			m[n].port = (uint16_t)atoi(colon + 1);
			if (strcmp(tok, "*") == 0)
				m[n].any_ip = 1;
			else if (inet_pton(AF_INET, tok, &m[n].ip) != 1)
				continue;
			colon = strchr(eq + 1, ':');
			if (!colon)
				continue;
			*colon = 0;
			m[n].cid = (uint32_t)strtoul(eq + 1, NULL, 0);
			m[n].vport = (uint32_t)strtoul(colon + 1, NULL, 0);
		}
		n++;
	}
	return n;
}

static const struct map *find_map(const struct sockaddr *a, socklen_t len, int listen)
{
	static struct map cm[16], lm[16];
	static int ncm = -1, nlm = -1;
	const struct sockaddr_in *in = (const struct sockaddr_in *)a;
	int i;
	if (!a || len < (socklen_t)sizeof(*in) || a->sa_family != AF_INET)
		return NULL;
	if (ncm < 0) {
		ncm = parse_map("VSOCK_CONNECT", cm, 16, 0);
		nlm = parse_map("VSOCK_LISTEN", lm, 16, 1);
	}
	if (listen) {
		for (i = 0; i < nlm; i++)
			if (lm[i].port == ntohs(in->sin_port))
				return &lm[i];
	} else {
		for (i = 0; i < ncm; i++)
			if (cm[i].port == ntohs(in->sin_port) && (cm[i].any_ip || cm[i].ip == in->sin_addr.s_addr))
				return &cm[i];
	}
	return NULL;
}

/* Replace the TCP socket behind fd with a vsock socket, keeping the number. */
static int swap_to_vsock(int fd)
{
	int type = SOCK_STREAM, fl, nfd;
	socklen_t tl = sizeof(type);
	get_getsockopt()(fd, SOL_SOCKET, SO_TYPE, &type, &tl);
	fl = fcntl(fd, F_GETFL);
	nfd = vsock_socket(type | ((fl != -1 && (fl & O_NONBLOCK)) ? SOCK_NONBLOCK : 0));
	if (nfd == -1)
		return -1;
	if (dup2(nfd, fd) == -1) {
		int e = errno;
		get_close()(nfd);
		errno = e;
		return -1;
	}
	get_close()(nfd);
	unmark(nfd);
	mark(fd);
	fds[fd].mapped = 1;
	return 0;
}

/* ---------------- the socket calls ---------------- */

int socket(int domain, int type, int protocol)
{
	if (domain == AF_VSOCK)
		return vsock_socket(type);
	return get_socket()(domain, type, protocol);
}

int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	const struct map *m;
	if (addr && addr->sa_family == AF_VSOCK) {
		const struct sockaddr_vm *vm = (const struct sockaddr_vm *)addr;
		if (len < (socklen_t)sizeof(*vm)) {
			errno = EINVAL;
			return -1;
		}
		return vsock_bind(fd, vm->svm_cid, vm->svm_port);
	}
	if (!is_vs(fd) && (m = find_map(addr, len, 1)) != NULL) {
		if (swap_to_vsock(fd) != 0)
			return -1;
		memcpy(&fds[fd].in_local, addr, sizeof(struct sockaddr_in));
		return vsock_bind(fd, VMADDR_CID_ANY, m->vport);
	}
	return get_bind()(fd, addr, len);
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	const struct map *m;
	if (addr && addr->sa_family == AF_VSOCK) {
		const struct sockaddr_vm *vm = (const struct sockaddr_vm *)addr;
		if (len < (socklen_t)sizeof(*vm)) {
			errno = EINVAL;
			return -1;
		}
		return vsock_connect(fd, vm->svm_cid, vm->svm_port);
	}
	if (!is_vs(fd) && (m = find_map(addr, len, 0)) != NULL) {
		if (swap_to_vsock(fd) != 0)
			return -1;
		memcpy(&fds[fd].in_peer, addr, sizeof(struct sockaddr_in));
		fds[fd].in_local.sin_family = AF_INET;
		fds[fd].in_local.sin_len = sizeof(struct sockaddr_in);
		return vsock_connect(fd, m->cid, m->vport);
	}
	return get_connect()(fd, addr, len);
}

int listen(int fd, int backlog)
{
	int r;
	if (is_vs(fd))
		return vsock_listen(fd, backlog);
	r = get_listen()(fd, backlog);
	if (r == -1 && recheck(fd, errno))
		return vsock_listen(fd, backlog);
	return r;
}

static int accept_common(int fd, struct sockaddr *addr, socklen_t *alen, int flags, int four)
{
	struct sockaddr_vm peer;
	int nfd, r;
	if (!is_vs(fd)) {
		r = four ? get_accept4()(fd, addr, alen, flags) : get_accept()(fd, addr, alen);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	nfd = accept_flags(fd, &peer, flags);
	if (nfd == -1)
		return -1;
	if (fds[fd].mapped) {
		struct sockaddr_in in;
		memset(&in, 0, sizeof(in));
		in.sin_len = sizeof(in);
		in.sin_family = AF_INET;
		in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		in.sin_port = htons((uint16_t)peer.svm_port);
		fds[nfd].mapped = 1;
		fds[nfd].in_peer = in;
		fds[nfd].in_local = fds[fd].in_local;
		put_addr(&in, sizeof(in), addr, alen);
	} else {
		put_addr(&peer, sizeof(peer), addr, alen);
	}
	return nfd;
}

int accept(int fd, struct sockaddr *addr, socklen_t *alen)
{
	return accept_common(fd, addr, alen, 0, 0);
}

int accept4(int fd, struct sockaddr *addr, socklen_t *alen, int flags)
{
	return accept_common(fd, addr, alen, flags, 1);
}

static int name_common(int fd, struct sockaddr *addr, socklen_t *alen, int peer)
{
	struct vsock_dcmd_names n;
	struct sockaddr_vm a;
	if (fds[fd].mapped) {
		const struct sockaddr_in *in = peer ? &fds[fd].in_peer : &fds[fd].in_local;
		if (peer && in->sin_family != AF_INET) {
			errno = ENOTCONN;
			return -1;
		}
		put_addr(in, sizeof(*in), addr, alen);
		return 0;
	}
	if (names(fd, &n) != 0)
		return -1;
	if (peer) {
		if (n.peer.port == VMADDR_PORT_ANY) {
			errno = ENOTCONN;
			return -1;
		}
		vm_addr(&a, n.peer.cid, n.peer.port);
	} else {
		vm_addr(&a, n.local.cid, n.local.port);
	}
	put_addr(&a, sizeof(a), addr, alen);
	return 0;
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *alen)
{
	int r;
	if (is_vs(fd))
		return name_common(fd, addr, alen, 0);
	r = get_getsockname()(fd, addr, alen);
	if (r == -1 && recheck(fd, errno))
		return name_common(fd, addr, alen, 0);
	return r;
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *alen)
{
	int r;
	if (is_vs(fd))
		return name_common(fd, addr, alen, 1);
	r = get_getpeername()(fd, addr, alen);
	if (r == -1 && recheck(fd, errno))
		return name_common(fd, addr, alen, 1);
	return r;
}

static int vs_getsockopt(int fd, int level, int name, void *val, socklen_t *len)
{
	struct vsock_dcmd_opt op;
	if (level == IPPROTO_TCP) {
		/* TCP options asked of a socket that was moved onto vsock */
		if (val && len && *len >= sizeof(int)) {
			*(int *)val = (name == TCP_NODELAY) ? 1 : 0;
			*len = sizeof(int);
		}
		return 0;
	}
	op.level = level == AF_VSOCK ? AF_VSOCK : level;
	op.name = name;
	op.value = 0;
	if (dc(fd, VSOCK_DCMD_GETOPT, &op, sizeof(op)) != 0)
		return -1;
	if (!val || !len)
		return 0;
	if (level == AF_VSOCK && *len >= sizeof(uint64_t)) {
		uint64_t v = (uint64_t)op.value;
		memcpy(val, &v, sizeof(v));
		*len = sizeof(v);
	} else if (*len >= sizeof(int)) {
		int v = (int)op.value;
		memcpy(val, &v, sizeof(v));
		*len = sizeof(v);
	} else {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

static int vs_setsockopt(int fd, int level, int name, const void *val, socklen_t len)
{
	struct vsock_dcmd_opt op;
	if (level == IPPROTO_TCP)
		return 0; /* TCP tuning means nothing on vsock */
	if (level == SOL_SOCKET && name != SO_RCVBUF)
		return 0; /* SO_REUSEADDR, SO_KEEPALIVE, SO_LINGER, ...: accepted, no effect */
	op.level = level;
	op.name = name;
	if (len >= sizeof(uint64_t) && level == AF_VSOCK) {
		uint64_t v;
		memcpy(&v, val, sizeof(v));
		op.value = (int64_t)v;
	} else if (len >= sizeof(int)) {
		int v;
		memcpy(&v, val, sizeof(v));
		op.value = v;
	} else {
		errno = EINVAL;
		return -1;
	}
	return dc(fd, VSOCK_DCMD_SETOPT, &op, sizeof(op));
}

int getsockopt(int fd, int level, int name, void *val, socklen_t *len)
{
	int r;
	if (is_vs(fd))
		return vs_getsockopt(fd, level, name, val, len);
	r = get_getsockopt()(fd, level, name, val, len);
	if (r == -1 && recheck(fd, errno))
		return vs_getsockopt(fd, level, name, val, len);
	return r;
}

int setsockopt(int fd, int level, int name, const void *val, socklen_t len)
{
	int r;
	if (is_vs(fd))
		return vs_setsockopt(fd, level, name, val, len);
	r = get_setsockopt()(fd, level, name, val, len);
	if (r == -1 && recheck(fd, errno))
		return vs_setsockopt(fd, level, name, val, len);
	return r;
}

int shutdown(int fd, int how)
{
	int32_t h = how;
	int r;
	if (!is_vs(fd)) {
		r = get_shutdown()(fd, how);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	return dc(fd, VSOCK_DCMD_SHUTDOWN, &h, sizeof(h));
}

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	struct iovec iov;
	ssize_t r;
	iov.iov_base = (void *)buf;
	iov.iov_len = len;
	if (!is_vs(fd)) {
		r = get_send()(fd, buf, len, flags);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	if ((flags & ~(MSG_NOSIGNAL)) == 0)
		return write(fd, buf, len);
	return vs_sendv(fd, &iov, 1, flags);
}

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
	struct iovec iov;
	ssize_t r;
	iov.iov_base = buf;
	iov.iov_len = len;
	if (!is_vs(fd)) {
		r = get_recv()(fd, buf, len, flags);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	if (flags == 0)
		return read(fd, buf, len);
	return vs_recvv(fd, &iov, 1, flags, NULL);
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *to, socklen_t tolen)
{
	ssize_t r;
	if (!is_vs(fd)) {
		r = get_sendto()(fd, buf, len, flags, to, tolen);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	return send(fd, buf, len, flags); /* connected sockets: the address is not needed */
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from, socklen_t *fromlen)
{
	ssize_t r;
	if (!is_vs(fd)) {
		r = get_recvfrom()(fd, buf, len, flags, from, fromlen);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	r = recv(fd, buf, len, flags);
	if (r >= 0 && from && fromlen) {
		int e = errno;
		if (name_common(fd, from, fromlen, 1) != 0)
			*fromlen = 0;
		errno = e;
	}
	return r;
}

ssize_t sendmsg(int fd, const struct msghdr *m, int flags)
{
	ssize_t r;
	if (!is_vs(fd)) {
		r = get_sendmsg()(fd, m, flags);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	return vs_sendv(fd, m->msg_iov, (int)m->msg_iovlen, flags);
}

ssize_t recvmsg(int fd, struct msghdr *m, int flags)
{
	ssize_t r;
	int of = 0;
	if (!is_vs(fd)) {
		r = get_recvmsg()(fd, m, flags);
		if (r != -1 || !recheck(fd, errno))
			return r;
	}
	r = vs_recvv(fd, m->msg_iov, (int)m->msg_iovlen, flags, &of);
	if (r >= 0) {
		m->msg_flags = of;
		m->msg_controllen = 0;
		if (m->msg_name && m->msg_namelen) {
			socklen_t l = m->msg_namelen;
			if (name_common(fd, m->msg_name, &l, 1) == 0)
				m->msg_namelen = l;
			else
				m->msg_namelen = 0;
		}
	}
	return r;
}

int close(int fd)
{
	unmark(fd);
	return get_close()(fd);
}
