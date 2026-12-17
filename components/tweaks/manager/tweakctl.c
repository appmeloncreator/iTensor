/* tweakctl on|off NAME, tweakctl restart: what the Tweaks application needs root for, and no more (set-user-ID root). */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TWEAKS "/var/jb/usr/lib/TweakInject/"

int
main(int argc, char **argv)
{
	char on[1024], off[1024];
	struct stat st;

	if (setgid(0) != 0 || setuid(0) != 0) {
		perror("tweakctl: not root");
		return 1;
	}
	if (argc == 2 && strcmp(argv[1], "restart") == 0) {
		char *const args[] = { "hkreboot", "normal", NULL }, *const env[] = { NULL };

		execve("/hakios/bin/hkreboot", args, env);
		return 1;
	}
	if (argc != 3 || argv[2][0] == 0 || argv[2][0] == '.' || strchr(argv[2], '/') != NULL || strlen(argv[2]) > 200) {
		return 2;
	}
	snprintf(on, sizeof(on), TWEAKS "%s.plist", argv[2]);
	snprintf(off, sizeof(off), TWEAKS "%s.plist.off", argv[2]);
	if (strcmp(argv[1], "off") == 0) {
		return rename(on, off) == 0 ? 0 : 1;
	}
	if (strcmp(argv[1], "on") == 0) {
		/* (a package that was updated while its tweak was off has put its filter back: that one counts) */
		return lstat(on, &st) == 0 ? unlink(off) != 0 : rename(off, on) != 0;
	}
	return 2;
}
