/* hkreboot fastboot|normal|off: kern.hakios.reboot (zuma_usb_net.c): 1 into the bootloader, 2 a normal restart, 3 power off.
 * hkreboot clocks: the CPU governor on (kern.hakios.cpugov): idle clusters step down, busy ones go to the top of their ladders
 * (A720 1.8 GHz, X4 2.0 GHz; the boot loader leaves them at about 1.1 GHz). What rc.jobs runs at start.
 * hkreboot clocks fixed: the governor holding the tops instead. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

/* axassetsd (accessibility assets) spins at 150 % of a core retrying downloads it cannot make here: in the background,
 * once the package manager's launchctl is there, stop its job and keep it stopped. */
static void
quiet_spinners(void)
{
	static const char *lc = "/var/jb/usr/bin/launchctl";
	/* (imagent, Messages' agent, the same at 150 % with no SIM and no network to reach) */
	static const char *jobs[] = { "system/com.apple.accessibility.axassetsd", "user/501/com.apple.imagent" };
	pid_t pid;
	int st;

	if (fork() != 0) {
		return;
	}
	setsid();
	for (int i = 0; i < 150 && access(lc, X_OK) != 0; i++) {
		sleep(2);
	}
	for (int round = 0; round < 3; round++) {   /* (launchd may bring it back as the session settles) */
		sleep(30);
		for (unsigned j = 0; j < sizeof(jobs) / sizeof(jobs[0]); j++) {
			char *off[] = { (char *)lc, "disable", (char *)jobs[j], NULL };
			char *out[] = { (char *)lc, "bootout", (char *)jobs[j], NULL };

			if (posix_spawn(&pid, lc, NULL, NULL, off, environ) == 0) {
				waitpid(pid, &st, 0);
			}
			if (posix_spawn(&pid, lc, NULL, NULL, out, environ) == 0) {
				waitpid(pid, &st, 0);
			}
		}
	}
	_exit(0);
}

static int
clocks(int follow)
{
	char now[200] = "";
	size_t n = sizeof(now) - 1;

	if (sysctlbyname("kern.hakios.cpugov", NULL, NULL, &follow, sizeof(follow)) != 0) {
		perror("hkreboot clocks: kern.hakios.cpugov");
		return 1;
	}
	if (sysctlbyname("kern.hakios.cpugov_stat", now, &n, NULL, 0) == 0) {
		printf("hkreboot clocks: %s\n", now);
	}
	fflush(stdout);
	quiet_spinners();
	return 0;
}

int
main(int argc, char **argv)
{
	int v;

	if (argc >= 3 && strcmp(argv[1], "peek") == 0) {
		/* hkreboot peek 0xADDR: one listed register (kern.hakios.peek_reg) */
		int at = (int)strtoul(argv[2], NULL, 0), v = 0;
		size_t n = sizeof(v);

		if (sysctlbyname("kern.hakios.peek_reg", NULL, NULL, &at, sizeof(at)) != 0 ||
		    sysctlbyname("kern.hakios.peek_reg", &v, &n, NULL, 0) != 0) {
			perror("hkreboot peek: kern.hakios.peek_reg");
			return 1;
		}
		printf("%08x: %08x\n", (unsigned)at, (unsigned)v);
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "clocks") == 0) {
		return clocks(!(argc >= 3 && strcmp(argv[2], "fixed") == 0));
	}
	if (argc < 2 || (strcmp(argv[1], "fastboot") != 0 && strcmp(argv[1], "normal") != 0 && strcmp(argv[1], "off") != 0)) {
		int r = 0;
		size_t n = sizeof(r);

		printf("usage: hkreboot fastboot|normal|off|clocks [fixed] (kern.hakios.reboot %s)\n",
		    sysctlbyname("kern.hakios.reboot", &r, &n, NULL, 0) == 0 ? "present" : "MISSING");
		return 2;
	}
	v = strcmp(argv[1], "normal") == 0 ? 2 : strcmp(argv[1], "off") == 0 ? 3 : 1;
	printf("hkreboot: %s\n", v == 1 ? "into fastboot" : v == 3 ? "power off" : "a normal restart");
	fflush(stdout);
	if (sysctlbyname("kern.hakios.reboot", NULL, NULL, &v, sizeof(v)) != 0) {
		perror("hkreboot: kern.hakios.reboot");
		return 1;
	}
	return 0;
}
