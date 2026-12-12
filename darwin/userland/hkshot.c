/* hkshot: the panel as shown (kern.hakios.fbshot) to standard output: u32 width, u32 height, BGRA rows.
 * hkshot log: the kernel's message buffer (kern.msgbuf), where the Metal plug-in's and the GPU driver's lines go. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

int proc_kmsgbuf(void *buffer, uint32_t buffersize);   /* libproc: what dmesg reads */

static int
dump(const char *name)
{
	size_t n = 0;
	char *buf;

	if (sysctlbyname(name, NULL, &n, NULL, 0) != 0 || (buf = malloc(n + 1)) == NULL) {
		perror(name);
		return 1;
	}
	if (sysctlbyname(name, buf, &n, NULL, 0) != 0) {
		perror(name);
		return 1;
	}
	fwrite(buf, 1, n, stdout);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "log") == 0) {
		uint32_t room = 4 << 20;
		char *buf = malloc(room);
		int n = buf ? proc_kmsgbuf(buf, room) : 0;

		if (n <= 0) {
			perror("hkshot log: proc_kmsgbuf");
			return 1;
		}
		fwrite(buf, 1, (size_t)n, stdout);
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "rec") == 0) {
		/* hkshot rec: the display's recording (boot-arg rec_secs=; kern.hakios.rec in 4 MiB pieces), to standard output */
		size_t room = 4u << 20;
		char *buf = malloc(room);
		int off = 0;

		for (;;) {
			size_t n = room;

			if (buf == NULL || sysctlbyname("kern.hakios.rec_off", NULL, NULL, &off, sizeof(off)) != 0 ||
			    sysctlbyname("kern.hakios.rec", buf, &n, NULL, 0) != 0) {
				perror("hkshot rec");
				return 1;
			}
			if (n == 0) {
				off = -1;       /* (the recording goes on) */
				sysctlbyname("kern.hakios.rec_off", NULL, NULL, &off, sizeof(off));
				return 0;
			}
			fwrite(buf, 1, n, stdout);
			off += (int)n;
		}
	}
	return dump("kern.hakios.fbshot");
}
