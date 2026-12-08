/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "uapi/tgw_ring.h"

_Static_assert(sizeof(struct tgw_sample) == 40, "tgw_sample ABI must be 40 bytes");
_Static_assert(sizeof(struct tgw_ring_stats) == 40, "tgw_ring_stats ABI must be 40 bytes");
_Static_assert(sizeof(struct tgw_sim_config) == 16, "tgw_sim_config ABI must be 16 bytes");

static void print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-d /dev/tgw_ring] <command> [args...]\n"
		"\n"
		"Commands:\n"
		"  stats                   Print ring counters and simulator state\n"
		"  reset                   Clear ring buffer and counters\n"
		"  sim <on|off> [ms]       Configure periodic kernel timer simulator\n"
		"  fault                   Inject a high-temp / fault telemetry sample\n"
		"  inject                  Write one sample (42.500C, 3.250A, 0.350g)\n"
		"  monitor [count]         Poll & read samples (count=0 for continuous)\n"
		"  selftest                Run automated driver ABI, poll, fault & overflow checks\n",
		prog);
}

static int open_dev(const char *path, int flags)
{
	int fd = open(path, flags);
	if (fd < 0)
		fprintf(stderr, "error: open(%s): %s\n", path, strerror(errno));
	return fd;
}

static void print_sample(const struct tgw_sample *s)
{
	printf("seq=%-4u uid=0x%08x temp=%.3fC current=%.3fA vib=%.3fg batt=%umV rssi=%ddBm flags=0x%02x ts_ns=%llu\n",
	       (unsigned int)s->sequence,
	       (unsigned int)s->device_uid,
	       (double)s->temp_mc / 1000.0,
	       (double)s->current_ma / 1000.0,
	       (double)s->vibration_mg / 1000.0,
	       (unsigned int)s->battery_mv,
	       (int)s->rssi_dbm,
	       (unsigned int)s->flags,
	       (unsigned long long)s->timestamp_ns);
}

static int cmd_stats(const char *dev_path)
{
	struct tgw_ring_stats stats;
	int fd = open_dev(dev_path, O_RDONLY);
	if (fd < 0)
		return 1;

	if (ioctl(fd, TGW_IOC_GET_STATS, &stats) < 0) {
		perror("ioctl(TGW_IOC_GET_STATS)");
		close(fd);
		return 1;
	}
	close(fd);

	printf("produced=%llu consumed=%llu dropped=%llu depth=%u/%u sim=%s period_ms=%u\n",
	       (unsigned long long)stats.produced,
	       (unsigned long long)stats.consumed,
	       (unsigned long long)stats.dropped,
	       (unsigned int)stats.depth,
	       (unsigned int)stats.capacity,
	       stats.sim_enabled ? "on" : "off",
	       (unsigned int)stats.sim_period_ms);
	return 0;
}

static int cmd_simple_ioctl(const char *dev_path, unsigned long req, const char *name)
{
	int fd = open_dev(dev_path, O_RDWR);
	if (fd < 0)
		return 1;

	if (ioctl(fd, req) < 0) {
		fprintf(stderr, "ioctl(%s): %s\n", name, strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);
	return 0;
}

static int cmd_sim(const char *dev_path, int argc, char **argv)
{
	struct tgw_sim_config cfg;
	int fd;

	if (argc < 1) {
		fprintf(stderr, "error: sim requires <on|off> [period_ms]\n");
		return 2;
	}

	memset(&cfg, 0, sizeof(cfg));
	if (strcmp(argv[0], "on") == 0) {
		cfg.enable = 1;
	} else if (strcmp(argv[0], "off") == 0) {
		cfg.enable = 0;
	} else {
		fprintf(stderr, "error: expected 'on' or 'off', got '%s'\n", argv[0]);
		return 2;
	}

	if (argc >= 2)
		cfg.period_ms = (unsigned int)strtoul(argv[1], NULL, 10);
	else
		cfg.period_ms = 500;

	fd = open_dev(dev_path, O_RDWR);
	if (fd < 0)
		return 1;

	if (ioctl(fd, TGW_IOC_SET_SIM, &cfg) < 0) {
		perror("ioctl(TGW_IOC_SET_SIM)");
		close(fd);
		return 1;
	}
	close(fd);
	printf("sim=%s period_ms=%u\n", cfg.enable ? "on" : "off", (unsigned int)cfg.period_ms);
	return 0;
}

static int cmd_inject(const char *dev_path)
{
	struct tgw_sample sample;
	ssize_t n;
	int fd;

	memset(&sample, 0, sizeof(sample));
	sample.device_uid = 0x32000001U;
	sample.temp_mc = 42500;
	sample.current_ma = 3250;
	sample.vibration_mg = 350;
	sample.battery_mv = 3720;
	sample.rssi_dbm = -58;
	sample.flags = TGW_FLAG_CALIBRATED;

	fd = open_dev(dev_path, O_WRONLY);
	if (fd < 0)
		return 1;

	n = write(fd, &sample, sizeof(sample));
	close(fd);
	if (n != (ssize_t)sizeof(sample)) {
		perror("write(tgw_sample)");
		return 1;
	}
	printf("injected 1 sample (%zu bytes)\n", sizeof(sample));
	return 0;
}

static int cmd_monitor(const char *dev_path, unsigned long count)
{
	unsigned long seen = 0;
	int fd = open_dev(dev_path, O_RDONLY);
	if (fd < 0)
		return 1;

	while (count == 0 || seen < count) {
		struct pollfd pfd;
		struct tgw_sample sample;
		ssize_t n;
		int rc;

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 5000);
		if (rc < 0) {
			perror("poll");
			close(fd);
			return 1;
		}
		if (rc == 0) {
			fprintf(stderr, "monitor timed out waiting for samples\n");
			close(fd);
			return 1;
		}
		n = read(fd, &sample, sizeof(sample));
		if (n != (ssize_t)sizeof(sample)) {
			perror("read");
			close(fd);
			return 1;
		}
		print_sample(&sample);
		seen++;
	}

	close(fd);
	return 0;
}

static int cmd_selftest(const char *dev_path)
{
	struct tgw_ring_stats stats;
	struct tgw_sim_config sim;
	struct tgw_sample tx, rx;
	struct pollfd pfd;
	ssize_t n;
	int fd, nb_fd, rc;
	unsigned int i;

	fd = open_dev(dev_path, O_RDWR);
	if (fd < 0)
		return 1;

	memset(&sim, 0, sizeof(sim));

	/* 1. Reset ring and verify zeroed counters */
	if (ioctl(fd, TGW_IOC_RESET) < 0) {
		perror("selftest: TGW_IOC_RESET");
		goto fail;
	}
	if (ioctl(fd, TGW_IOC_GET_STATS, &stats) < 0) {
		perror("selftest: TGW_IOC_GET_STATS");
		goto fail;
	}
	if (stats.depth != 0 || stats.produced != 0 || stats.dropped != 0 || stats.capacity == 0) {
		fprintf(stderr, "selftest: unexpected initial stats after reset\n");
		goto fail;
	}

	/* 2. Non-blocking read on empty ring must yield -1 / EAGAIN */
	nb_fd = open_dev(dev_path, O_RDONLY | O_NONBLOCK);
	if (nb_fd < 0)
		goto fail;
	n = read(nb_fd, &rx, sizeof(rx));
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "selftest: expected EAGAIN on empty read, got n=%zd errno=%d\n", n, errno);
		close(nb_fd);
		goto fail;
	}
	close(nb_fd);

	/* 3. Write known sample -> poll() POLLIN -> read() exact round-trip */
	memset(&tx, 0, sizeof(tx));
	tx.device_uid = 0x32000001U;
	tx.sequence = 77U;
	tx.temp_mc = 42500;
	tx.current_ma = 3250;
	tx.vibration_mg = 350;
	tx.battery_mv = 3720;
	tx.rssi_dbm = -58;
	tx.flags = TGW_FLAG_CALIBRATED;

	if (write(fd, &tx, sizeof(tx)) != (ssize_t)sizeof(tx)) {
		perror("selftest: write");
		goto fail;
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	rc = poll(&pfd, 1, 1000);
	if (rc != 1 || !(pfd.revents & POLLIN)) {
		fprintf(stderr, "selftest: poll did not signal POLLIN\n");
		goto fail;
	}
	if (read(fd, &rx, sizeof(rx)) != (ssize_t)sizeof(rx)) {
		perror("selftest: read");
		goto fail;
	}
	if (rx.device_uid != tx.device_uid || rx.sequence != tx.sequence ||
	    rx.temp_mc != tx.temp_mc || rx.current_ma != tx.current_ma ||
	    rx.vibration_mg != tx.vibration_mg || rx.battery_mv != tx.battery_mv ||
	    rx.rssi_dbm != tx.rssi_dbm || rx.flags != tx.flags || rx.timestamp_ns == 0) {
		fprintf(stderr, "selftest: read sample mismatch\n");
		goto fail;
	}

	/* 4. Fault injection via ioctl */
	if (ioctl(fd, TGW_IOC_INJECT_FAULT) < 0) {
		perror("selftest: TGW_IOC_INJECT_FAULT");
		goto fail;
	}
	if (read(fd, &rx, sizeof(rx)) != (ssize_t)sizeof(rx)) {
		perror("selftest: read fault");
		goto fail;
	}
	if (rx.temp_mc != 92500 || (rx.flags & TGW_FLAG_FAULT) == 0) {
		fprintf(stderr, "selftest: fault sample mismatch (temp=%d flags=0x%x)\n",
			rx.temp_mc, rx.flags);
		goto fail;
	}

	/* 5. Kernel timer generator -> poll/read 3 samples -> disable */
	memset(&sim, 0, sizeof(sim));
	sim.enable = 1;
	sim.period_ms = 50;
	sim.device_uid = 0x32000001U;
	if (ioctl(fd, TGW_IOC_SET_SIM, &sim) < 0) {
		perror("selftest: enable sim");
		goto fail;
	}
	for (i = 0; i < 3; i++) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 2000);
		if (rc != 1 || read(fd, &rx, sizeof(rx)) != (ssize_t)sizeof(rx)) {
			fprintf(stderr, "selftest: failed receiving timer sample %u\n", i);
			goto fail;
		}
	}
	sim.enable = 0;
	if (ioctl(fd, TGW_IOC_SET_SIM, &sim) < 0) {
		perror("selftest: disable sim");
		goto fail;
	}

	/* 6. Ring overflow test -> verify ENOSPC and dropped counter */
	if (ioctl(fd, TGW_IOC_RESET) < 0) {
		perror("selftest: reset before overflow");
		goto fail;
	}
	for (i = 0; i < stats.capacity; i++) {
		tx.sequence = i + 1;
		if (write(fd, &tx, sizeof(tx)) != (ssize_t)sizeof(tx)) {
			fprintf(stderr, "selftest: unexpected fill failure at %u\n", i);
			goto fail;
		}
	}
	n = write(fd, &tx, sizeof(tx));
	if (n != -1 || errno != ENOSPC) {
		fprintf(stderr, "selftest: expected ENOSPC on full ring, got n=%zd errno=%d\n", n, errno);
		goto fail;
	}
	if (ioctl(fd, TGW_IOC_GET_STATS, &stats) < 0 || stats.dropped < 1) {
		fprintf(stderr, "selftest: dropped counter did not increment\n");
		goto fail;
	}

	/* 7. Final reset */
	if (ioctl(fd, TGW_IOC_RESET) < 0) {
		perror("selftest: final reset");
		goto fail;
	}

	close(fd);
	printf("TGW_SELFTEST: PASS (capacity=%u)\n", (unsigned int)stats.capacity);
	return 0;

fail:
	sim.enable = 0;
	(void)ioctl(fd, TGW_IOC_SET_SIM, &sim);
	close(fd);
	return 1;
}

int main(int argc, char **argv)
{
	const char *dev_path = "/dev/" TGW_DEVICE_NAME;
	int opt;

	while ((opt = getopt(argc, argv, "d:h")) != -1) {
		switch (opt) {
		case 'd':
			dev_path = optarg;
			break;
		case 'h':
			print_usage(argv[0]);
			return 0;
		default:
			print_usage(argv[0]);
			return 2;
		}
	}

	if (optind >= argc) {
		print_usage(argv[0]);
		return 2;
	}

	const char *cmd = argv[optind];
	int rem_argc = argc - optind - 1;
	char **rem_argv = argv + optind + 1;

	if (strcmp(cmd, "stats") == 0)
		return cmd_stats(dev_path);
	if (strcmp(cmd, "reset") == 0)
		return cmd_simple_ioctl(dev_path, TGW_IOC_RESET, "TGW_IOC_RESET");
	if (strcmp(cmd, "fault") == 0)
		return cmd_simple_ioctl(dev_path, TGW_IOC_INJECT_FAULT, "TGW_IOC_INJECT_FAULT");
	if (strcmp(cmd, "sim") == 0)
		return cmd_sim(dev_path, rem_argc, rem_argv);
	if (strcmp(cmd, "inject") == 0)
		return cmd_inject(dev_path);
	if (strcmp(cmd, "monitor") == 0) {
		unsigned long count = rem_argc >= 1 ? strtoul(rem_argv[0], NULL, 10) : 5UL;
		return cmd_monitor(dev_path, count);
	}
	if (strcmp(cmd, "selftest") == 0)
		return cmd_selftest(dev_path);

	fprintf(stderr, "error: unknown command '%s'\n", cmd);
	print_usage(argv[0]);
	return 2;
}
