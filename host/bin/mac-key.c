// mac-key: send Ctrl+<arrow> to the hosted macOS (up|down|left|right).
// Replaces the Python script to eliminate ~9 ms interpreter startup overhead on
// four-finger touchpad swipes triggered by InputActions.
//
// Build: cc -O2 -Wall -Wextra -o ~/.local/bin/mac-key mac-key.c
// Run by InputActions (inputactions/config.yaml) on a four-finger swipe in the macOS window.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct xnu_ev {
	uint16_t type;
	uint16_t code;
	int32_t value;
};

static int open_input_fd(void)
{
	const char *env = getenv("INPUT_IN");
	if (env && env[0])
		return open(env, O_WRONLY | O_APPEND | O_CLOEXEC);
	int fd = open("/dev/xnu-input", O_WRONLY | O_CLOEXEC);
	if (fd >= 0)
		return fd;
	return open("/var/tmp/xnu-input", O_WRONLY | O_APPEND | O_CLOEXEC);
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: %s up|down|left|right\n", argv[0]);
		return 2;
	}
	uint16_t key = 0;
	if (!strcmp(argv[1], "up")) key = 103;
	else if (!strcmp(argv[1], "down")) key = 108;
	else if (!strcmp(argv[1], "left")) key = 105;
	else if (!strcmp(argv[1], "right")) key = 106;
	else {
		fprintf(stderr, "mac-key: unknown direction %s\n", argv[1]);
		return 2;
	}

	int fd = open_input_fd();
	if (fd < 0) {
		perror("mac-key: open input");
		return 1;
	}

	const uint16_t CTRL = 29, EV_KEY = 1, EV_SYN = 0;
	struct xnu_ev press[4] = {
		{ EV_KEY, CTRL, 1 }, { EV_SYN, 0, 0 },
		{ EV_KEY, key,  1 }, { EV_SYN, 0, 0 },
	};
	struct xnu_ev release[4] = {
		{ EV_KEY, key,  0 }, { EV_SYN, 0, 0 },
		{ EV_KEY, CTRL, 0 }, { EV_SYN, 0, 0 },
	};

	if (write(fd, press, sizeof(press)) != (ssize_t)sizeof(press)) {
		perror("mac-key: write press");
		close(fd);
		return 1;
	}
	struct timespec ts = { 0, 30 * 1000 * 1000 };
	nanosleep(&ts, NULL);
	if (write(fd, release, sizeof(release)) != (ssize_t)sizeof(release)) {
		perror("mac-key: write release");
		close(fd);
		return 1;
	}
	close(fd);
	return 0;
}
