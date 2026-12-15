/* SPDX-License-Identifier: Apache-2.0 */
/* vsockctl: print the driver's state and counters. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <vsock/vm_sockets.h>

int main(int argc, char **argv)
{
	struct vsock_stats st;
	int fd = open("/dev/vsock", O_RDWR), r;
	(void)argc, (void)argv;
	if (fd == -1) {
		fprintf(stderr, "vsockctl: /dev/vsock: %s (is vsockd running?)\n", strerror(errno));
		return 1;
	}
	memset(&st, 0, sizeof(st));
	r = devctl(fd, VSOCK_DCMD_STATS, &st, sizeof(st), NULL);
	close(fd);
	if (r != EOK) {
		fprintf(stderr, "vsockctl: %s\n", strerror(r));
		return 1;
	}
	printf("vsockd pid %u, up %llu.%03llu s, interrupt pulse priority %u\n", st.driver_pid,
	       (unsigned long long)(st.uptime_ms / 1000), (unsigned long long)(st.uptime_ms % 1000), st.driver_prio);
	printf("guest CID          %llu\n", (unsigned long long)st.guest_cid);
	printf("features           %#llx (%s%s)\n",
	       (unsigned long long)st.features_lo | ((unsigned long long)st.features_hi << 32),
	       "VERSION_1", (st.features_lo & 2) ? ", SEQPACKET" : "");
	printf("queues             rx %u, tx %u descriptors\n", st.rx_queue_size, st.tx_queue_size);
	printf("sockets            %u (%u connected, %u listening)\n", st.sockets, st.connections, st.listeners);
	printf("packets            rx %llu, tx %llu\n", (unsigned long long)st.rx_pkts, (unsigned long long)st.tx_pkts);
	printf("payload bytes      rx %llu, tx %llu\n", (unsigned long long)st.rx_bytes, (unsigned long long)st.tx_bytes);
	printf("resets             rx %llu, tx %llu, transport %llu\n", (unsigned long long)st.rx_rst,
	       (unsigned long long)st.tx_rst, (unsigned long long)st.transport_resets);
	printf("credit             updates sent %llu, requests sent %llu\n",
	       (unsigned long long)st.credit_updates_tx, (unsigned long long)st.credit_requests_tx);
	printf("refused            by policy %llu, no listener %llu\n", (unsigned long long)st.refused_policy,
	       (unsigned long long)st.refused_no_listener);
	printf("interrupts         %llu (%s), tx ring full %llu, rx dropped %llu\n", (unsigned long long)st.irqs,
	       st.msix ? "MSI-X" : "INTx",
	       (unsigned long long)st.tx_ring_full, (unsigned long long)st.rx_dropped);
	return 0;
}
