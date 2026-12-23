/*
 * hakios-mmsd (root): HTTP to the carrier's MMS server over the cellular utun (hakios-datad), for the Messages bridge
 * in imagent (libhakios-sms), which builds and reads the MMS PDUs itself. Requests are files in
 * /var/mobile/Library/SMS/hakios-mms (the bridge's, mobile):
 *   ID.get   one line: the URL (from a notification)          -> ID.body, then ID.done ("STATUS LENGTH")
 *   ID.post  one line: the URL (the MMSC); ID.pdu the request  -> ID.body, then ID.done
 * A host is resolved with the carrier's DNS and given a host route through the utun ("hakios-datad route").
 * Never logs a URL, a body or an address: request ids, status codes and lengths only.
 *   hakios-mmsd          run
 *   hakios-mmsd get URL  one GET, prints "status length" (a test)
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef IP_BOUND_IF
#define IP_BOUND_IF 25
#endif

#define DIR_MMS "/var/mobile/Library/SMS/hakios-mms"
#define MAXBODY (3 * 1024 * 1024)

static void
say(const char *fmt, const char *a, long n)
{
	FILE *f = fopen("/var/log/hakios-mms.log", "a");
	char ts[32];
	time_t t = time(NULL);

	strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", localtime(&t));
	if (f) {
		fprintf(f, "%s ", ts);
		fprintf(f, fmt, a ? a : "", n);
		fputc('\n', f);
		fclose(f);
	}
}

static int
capture(char *const argv[], char *out, size_t room)
{
	int p[2];
	pid_t pid;
	int st = 0;
	ssize_t n = 0, k;

	if (pipe(p) != 0) {
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		dup2(p[1], 1);
		close(p[0]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	while (pid > 0 && (k = read(p[0], out + n, room - 1 - (size_t)n)) > 0) {
		n += k;
	}
	close(p[0]);
	out[n > 0 ? n : 0] = 0;
	if (pid > 0) {
		waitpid(pid, &st, 0);
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
ifindex(void)
{
	char name[32] = "";
	FILE *f = fopen("/var/run/hakios-data.if", "r");

	if (!f) {
		return 0;
	}
	if (!fgets(name, sizeof(name), f)) {
		name[0] = 0;
	}
	fclose(f);
	name[strcspn(name, "\r\n")] = 0;
	return name[0] ? (int)if_nametoindex(name) : 0;
}

/* host -> IPv4 through the carrier's DNS, with a host route through the utun */
static int
reach(const char *host, struct in_addr *a)
{
	char ip[64];

	if (inet_pton(AF_INET, host, a) != 1) {
		char *r[] = { "/var/jb/usr/libexec/hakios-datad", "resolve", "-p", (char *)host, NULL };
		if (capture(r, ip, sizeof(ip)) != 0) {
			return -1;
		}
		ip[strcspn(ip, "\r\n")] = 0;
		if (inet_pton(AF_INET, ip, a) != 1) {
			return -1;
		}
	} else {
		strlcpy(ip, host, sizeof(ip));
	}
	{
		const uint8_t *b = (const uint8_t *)a;
		const char *k = b[0] == 10 ? "private 10/8" : (b[0] == 172 && (b[1] & 0xf0) == 16) ? "private 172.16/12" :
		    (b[0] == 192 && b[1] == 168) ? "private 192.168/16" : (b[0] == 100 && (b[1] & 0xc0) == 64) ? "carrier-grade 100.64/10" : "public";
		say("server address kind: %s", k, 0);
	}
	char *rt[] = { "/var/jb/usr/libexec/hakios-datad", "route", ip, NULL };
	char junk[8];
	capture(rt, junk, sizeof(junk));
	memset(ip, 0, sizeof(ip));
	return 0;
}

/* http://host[:port]/path -> parts */
static int
split_url(const char *url, char *host, size_t hroom, int *port, const char **path)
{
	const char *p, *slash, *colon;

	if (strncasecmp(url, "http://", 7) != 0) {
		return -1;
	}
	p = url + 7;
	slash = strchr(p, '/');
	if (!slash) {
		slash = p + strlen(p);
	}
	colon = memchr(p, ':', (size_t)(slash - p));
	size_t hl = (size_t)((colon ? colon : slash) - p);
	if (hl == 0 || hl >= hroom) {
		return -1;
	}
	memcpy(host, p, hl);
	host[hl] = 0;
	*port = colon ? atoi(colon + 1) : 80;
	*path = *slash ? slash : "/";
	return 0;
}

/* one HTTP/1.1 exchange; body (malloc'd) and status out */
static int
http(const char *method, const char *url, const unsigned char *req, size_t reqlen, unsigned char **body, size_t *blen)
{
	char host[256], head[2048];
	const char *path;
	int port, s, idx = ifindex(), status = -1;
	struct in_addr a;
	struct sockaddr_in to = { .sin_len = sizeof(to), .sin_family = AF_INET };
	struct timeval tv = { 30, 0 };
	unsigned char *buf = NULL;
	size_t got = 0, room = 65536;

	*body = NULL;
	*blen = 0;
	if (!idx || split_url(url, host, sizeof(host), &port, &path) != 0 || reach(host, &a) != 0) {
		return -1;
	}
	to.sin_port = htons((uint16_t)port);
	to.sin_addr = a;
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		return -1;
	}
	setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof(idx));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (connect(s, (struct sockaddr *)&to, sizeof(to)) != 0) {
		close(s);
		return -2;
	}
	int hl = snprintf(head, sizeof(head),
	    "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Android-Mms/2.0\r\n"
	    "x-wap-profile: http://www.google.com/oha/rdf/ua-profile-kila.xml\r\n"
	    "Accept: */*, application/vnd.wap.mms-message, application/vnd.wap.sic\r\n"
	    "Accept-Language: en-US\r\nConnection: close\r\n", method, path, host);
	if (req) {
		hl += snprintf(head + hl, sizeof(head) - (size_t)hl, "Content-Type: application/vnd.wap.mms-message\r\nContent-Length: %zu\r\n", reqlen);
	}
	hl += snprintf(head + hl, sizeof(head) - (size_t)hl, "\r\n");
	memset(host, 0, sizeof(host));
	if (send(s, head, (size_t)hl, 0) != hl || (req && send(s, req, reqlen, 0) != (ssize_t)reqlen)) {
		close(s);
		return -3;
	}
	memset(head, 0, sizeof(head));
	buf = malloc(room);
	for (;;) {
		if (got + 16384 > room) {
			if (room >= MAXBODY + 65536) {
				break;
			}
			room *= 2;
			buf = realloc(buf, room);
		}
		ssize_t k = recv(s, buf + got, room - got, 0);
		if (k <= 0) {
			break;
		}
		got += (size_t)k;
	}
	close(s);
	/* status line, headers, body (Content-Length or chunked or to the close) */
	unsigned char *end = NULL;
	for (size_t i = 0; i + 3 < got; i++) {
		if (memcmp(buf + i, "\r\n\r\n", 4) == 0) {
			end = buf + i + 4;
			break;
		}
	}
	if (!end || got < 12 || memcmp(buf, "HTTP/1.", 7) != 0) {
		free(buf);
		return -4;
	}
	status = atoi((char *)buf + 9);
	size_t hdrlen = (size_t)(end - buf), clen = got - hdrlen;
	int chunked = 0;
	for (unsigned char *l = buf; l < end; ) {
		unsigned char *nl = memchr(l, '\n', (size_t)(end - l));
		if (!nl) {
			break;
		}
		if (strncasecmp((char *)l, "Content-Length:", 15) == 0) {
			size_t v = (size_t)strtoul((char *)l + 15, NULL, 10);
			if (v < clen) {
				clen = v;
			}
		} else if (strncasecmp((char *)l, "Transfer-Encoding:", 18) == 0 && strstr((char *)l, "chunked") && strstr((char *)l, "chunked") < (char *)nl) {
			chunked = 1;
		}
		l = nl + 1;
	}
	unsigned char *out = malloc(clen + 1);
	size_t olen = 0;
	if (chunked) {
		unsigned char *p = end, *lim = buf + got;
		while (p < lim) {
			size_t n = (size_t)strtoul((char *)p, NULL, 16);
			unsigned char *nl = memchr(p, '\n', (size_t)(lim - p));
			if (!nl || n == 0) {
				break;
			}
			p = nl + 1;
			if (p + n > lim) {
				n = (size_t)(lim - p);
			}
			memcpy(out + olen, p, n);
			olen += n;
			p += n + 2;
		}
	} else {
		memcpy(out, end, clen);
		olen = clen;
	}
	free(buf);
	*body = out;
	*blen = olen;
	return status;
}

static char *
first_line(const char *path)
{
	static char line[2048];
	FILE *f = fopen(path, "r");

	if (!f) {
		return NULL;
	}
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return NULL;
	}
	fclose(f);
	line[strcspn(line, "\r\n")] = 0;
	return line;
}

static void
put_file(const char *path, const void *d, size_t n)
{
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return;
	}
	if (n) {
		write(fd, d, n);
	}
	fchown(fd, 501, 501);
	close(fd);
	rename(tmp, path);
}

static void
serve(const char *id, int post)
{
	char p[512], url[2048], done[64];
	unsigned char *req = NULL, *body = NULL;
	size_t reqlen = 0, blen = 0;
	int status;

	snprintf(p, sizeof(p), DIR_MMS "/%s.%s", id, post ? "post" : "get");
	char *l = first_line(p);
	if (!l) {
		return;
	}
	strlcpy(url, l, sizeof(url));
	memset(l, 0, strlen(l));
	unlink(p);
	if (post) {
		struct stat st;
		snprintf(p, sizeof(p), DIR_MMS "/%s.pdu", id);
		int fd = open(p, O_RDONLY);
		if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < MAXBODY) {
			req = malloc((size_t)st.st_size);
			reqlen = (size_t)read(fd, req, (size_t)st.st_size);
		}
		if (fd >= 0) {
			close(fd);
		}
		unlink(p);
		if (!req) {
			say("%s: no request body%ld", id, 0);
			return;
		}
	}
	status = -1;
	for (int t = 0; t < 3 && status < 0; t++) {
		status = http(post ? "POST" : "GET", url, req, reqlen, &body, &blen);
		if (status < 0) {
			sleep(3);
		}
	}
	memset(url, 0, sizeof(url));
	free(req);
	snprintf(p, sizeof(p), DIR_MMS "/%s.body", id);
	put_file(p, body, blen);
	free(body);
	snprintf(p, sizeof(p), DIR_MMS "/%s.done", id);
	snprintf(done, sizeof(done), "%d %zu\n", status, blen);
	put_file(p, done, strlen(done));
	say(post ? "%s: POST, status %ld" : "%s: GET, status %ld", id, status);
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "get") == 0) {
		unsigned char *b;
		size_t n;
		int s = http("GET", argv[2], NULL, 0, &b, &n);
		printf("%d %zu\n", s, n);
		free(b);
		return 0;
	}
	mkdir(DIR_MMS, 0755);
	chown(DIR_MMS, 501, 501);
	say("started%s%ld", "", 0);
	for (;;) {
		DIR *d = opendir(DIR_MMS);
		struct dirent *e;
		char id[128];

		while (d && (e = readdir(d)) != NULL) {
			size_t l = strlen(e->d_name);
			int post = l > 5 && strcmp(e->d_name + l - 5, ".post") == 0;
			int get = l > 4 && strcmp(e->d_name + l - 4, ".get") == 0;
			if ((post || get) && l < sizeof(id)) {
				strlcpy(id, e->d_name, sizeof(id));
				id[l - (post ? 5 : 4)] = 0;
				serve(id, post);
			}
		}
		if (d) {
			closedir(d);
		}
		usleep(500000);
	}
}
