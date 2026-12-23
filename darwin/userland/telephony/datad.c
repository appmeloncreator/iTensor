/*
 * hakios-datad: the Pixel 9 Pro's mobile data as a utun interface (root). The modem's internet bearer (CID 1, its
 * packets on the RAW queue's channel 181) is reached through the kernel's sysctls kern.hakios.modem_data_{conf,rx,tx}.
 * The interface gets the bearer's IPv4 address; only host routes are added (the carrier's DNS servers, and whatever
 * the MMS side asks for with "hakios-datad route HOSTIP"), so Wi-Fi stays the default route.
 * Never prints an address or a packet. Writes the interface's name to /var/run/hakios-data.if.
 *   hakios-datad            run (waits for the bearer)
 *   hakios-datad route IP   add a host route through the interface (run by the MMS side)
 *   hakios-datad resolve NAME   ask the carrier's DNS through the interface; prints the answer count only, or with
 *                               -p the first IPv4 address (for the MMS side: a server's address, not a person's)
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#define UTUN_CONTROL_NAME "com.apple.net.utun_control"
#define UTUN_OPT_IFNAME 2
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <CoreFoundation/CoreFoundation.h>

/* (12-22) SystemConfiguration, declared here (iOS SDK hides it): cellular as a network service when Wi-Fi is down */
typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef, CFStringRef, void *, void *);
extern Boolean SCDynamicStoreSetValue(SCDynamicStoreRef, CFStringRef, CFPropertyListRef);
extern Boolean SCDynamicStoreRemoveValue(SCDynamicStoreRef, CFStringRef);
/* (not in the iOS SDK: xnu's sys/kern_control.h and sys/sys_domain.h) */
#ifndef AF_SYSTEM
#define AF_SYSTEM 32
#define PF_SYSTEM AF_SYSTEM
#endif
#define SYSPROTO_CONTROL 2
#define AF_SYS_CONTROL 2
struct ctl_info { u_int32_t ctl_id; char ctl_name[96]; };
struct sockaddr_ctl { u_char sc_len; u_char sc_family; u_int16_t ss_sysaddr; u_int32_t sc_id; u_int32_t sc_unit; u_int32_t sc_reserved[5]; };
#define CTLIOCGINFO _IOWR('N', 3, struct ctl_info)
#ifndef IP_BOUND_IF
#define IP_BOUND_IF 25
#endif

static void
say(const char *fmt, const char *a)
{
	FILE *f = fopen("/var/log/hakios-data.log", "a");
	char ts[32];
	time_t t = time(NULL);

	strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", localtime(&t));
	if (f) {
		fprintf(f, "%s ", ts);
		fprintf(f, fmt, a ? a : "");
		fputc('\n', f);
		fclose(f);
	}
}

static int
conf(uint8_t c[12])
{
	size_t n = 12;

	return sysctlbyname("kern.hakios.modem_data_conf", c, &n, NULL, 0) == 0 && n == 12 ? 0 : -1;
}

static int
utun_open(char *name, size_t room)
{
	struct ctl_info info;
	struct sockaddr_ctl sc;
	socklen_t len = (socklen_t)room;
	int fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);

	if (fd < 0) {
		return -1;
	}
	memset(&info, 0, sizeof(info));
	strlcpy(info.ctl_name, UTUN_CONTROL_NAME, sizeof(info.ctl_name));
	if (ioctl(fd, CTLIOCGINFO, &info) < 0) {
		close(fd);
		return -1;
	}
	memset(&sc, 0, sizeof(sc));
	sc.sc_len = sizeof(sc);
	sc.sc_family = AF_SYSTEM;
	sc.ss_sysaddr = AF_SYS_CONTROL;
	sc.sc_id = info.ctl_id;
	sc.sc_unit = 0;         /* the next free utun */
	if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) < 0 ||
	    getsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, name, &len) < 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	return fd;
}

static int
run_quiet(char *const argv[])
{
	pid_t p = fork();
	int st = 0;

	if (p == 0) {
		int nul = open("/dev/null", O_WRONLY);
		dup2(nul, 1);
		dup2(nul, 2);
		execv(argv[0], argv);
		_exit(127);
	}
	if (p < 0) {
		return -1;
	}
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
host_route(const char *ifname, const uint8_t ip[4])
{
	char a[20];

	snprintf(a, sizeof(a), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
	char *del[] = { "/sbin/route", "-q", "-n", "delete", "-host", a, NULL };
	char *add[] = { "/sbin/route", "-q", "-n", "add", "-host", a, "-interface", (char *)ifname, NULL };
	run_quiet(del);
	return run_quiet(add);
}

static int
read_ifname(char *name, size_t room)
{
	FILE *f = fopen("/var/run/hakios-data.if", "r");

	if (!f) {
		return -1;
	}
	if (!fgets(name, (int)room, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	name[strcspn(name, "\r\n")] = 0;
	return name[0] ? 0 : -1;
}

/* one DNS A question to the carrier's first server, through the interface (the route to it is ours) */
static const char *dns_override;
static unsigned qtype = 1, aaaa_count;
static uint8_t aaaa_first[16];
static int
resolve(const char *host, uint8_t out[4], int *count)
{
	uint8_t c[12], q[300], r[1500];
	char ifname[32];
	size_t n = 0;
	int s, l;
	struct sockaddr_in to = { .sin_len = sizeof(to), .sin_family = AF_INET, .sin_port = htons(53) };
	struct timeval tv = { 5, 0 };
	unsigned idx;

	if (conf(c) != 0 || read_ifname(ifname, sizeof(ifname)) != 0 || (idx = if_nametoindex(ifname)) == 0) {
		return -1;
	}
	memcpy(&to.sin_addr, c + 4, 4);
	if (dns_override) {
		inet_pton(AF_INET, dns_override, &to.sin_addr);
		host_route(ifname, (uint8_t *)&to.sin_addr);
	}
	memset(q, 0, sizeof(q));
	q[0] = 0x4b; q[1] = 0x1d; q[2] = 1; q[5] = 1;   /* id, recursion desired, one question */
	n = 12;
	for (const char *p = host; *p;) {
		const char *d = strchr(p, '.');
		size_t k = d ? (size_t)(d - p) : strlen(p);
		if (k == 0 || k > 63 || n + k + 2 > sizeof(q) - 5) {
			return -1;
		}
		q[n++] = (uint8_t)k;
		memcpy(q + n, p, k);
		n += k;
		p += k + (d ? 1 : 0);
	}
	q[n++] = 0;
	q[n++] = 0; q[n++] = (uint8_t)qtype; q[n++] = 0; q[n++] = 1;
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		return -1;
	}
	setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof(idx));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof(to));
	l = (int)recv(s, r, sizeof(r), 0);
	close(s);
	if (l < 12 || r[0] != 0x4b || r[1] != 0x1d) {
		return -2;
	}
	*count = r[6] << 8 | r[7];
	/* skip the question, then the first A record */
	size_t o = 12;
	while (o < (size_t)l && r[o] != 0) {
		o += r[o] + 1;
	}
	o += 5;
	for (int i = 0; i < *count && o + 12 <= (size_t)l; i++) {
		if ((r[o] & 0xc0) == 0xc0) {
			o += 2;
		} else {
			while (o < (size_t)l && r[o] != 0) {
				o += r[o] + 1;
			}
			o++;
		}
		unsigned type = r[o] << 8 | r[o + 1], rdl = r[o + 8] << 8 | r[o + 9];
		o += 10;
		if (type == 28 && rdl == 16 && o + 16 <= (size_t)l) {
			if (!aaaa_count++) {
				memcpy(aaaa_first, r + o, 16);
			}
		}
		if (type == 1 && rdl == 4 && o + 4 <= (size_t)l) {
			memcpy(out, r + o, 4);
			return 0;
		}
		o += rdl;
	}
	return *count ? 1 : -3;
}

/* (a test, /var/run/hakios-data.check present: an outgoing packet's kind, never its addresses or contents) */
static unsigned
csum(const uint8_t *p, size_t n, uint32_t sum)
{
	for (size_t i = 0; i + 1 < n; i += 2) {
		sum += (uint32_t)(p[i] << 8 | p[i + 1]);
	}
	if (n & 1) {
		sum += (uint32_t)p[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return sum;
}

static void
check_out(const uint8_t *ip, size_t n, const uint8_t ours[4])
{
	char t[160];
	if (access("/var/run/hakios-data.check", F_OK) != 0 || n < 20 || (ip[0] >> 4) != 4) {
		return;
	}
	size_t ihl = (size_t)(ip[0] & 15) * 4, tl = (size_t)(ip[2] << 8 | ip[3]);
	unsigned proto = ip[9], iph_ok = csum(ip, ihl, 0) == 0xffff;
	int src_ours = memcmp(ip + 12, ours, 4) == 0;
	unsigned l4_ok = 2, flags = 0;
	if (tl <= n && tl > ihl && (proto == 6 || proto == 17)) {
		uint32_t ps = (uint32_t)(ip[12] << 8 | ip[13]) + (uint32_t)(ip[14] << 8 | ip[15]) + (uint32_t)(ip[16] << 8 | ip[17]) +
		    (uint32_t)(ip[18] << 8 | ip[19]) + proto + (uint32_t)(tl - ihl);
		l4_ok = csum(ip + ihl, tl - ihl, ps) == 0xffff;
		if (proto == 6) {
			flags = ip[ihl + 13];
		}
	}
	snprintf(t, sizeof(t), "out: proto %u, %zu bytes (ip total %zu), source ours %d, ip sum ok %u, l4 sum ok %u, tcp flags 0x%02x, df %d",
	    proto, n, tl, src_ours, iph_ok, l4_ok, flags, (ip[6] & 0x40) != 0);
	say("%s", t);
}

/* ---- (12-22) all servers over cellular while Wi-Fi is down ---- */
static int
wifi_up(void)
{
	struct ifaddrs *l, *i;
	int up = 0;
	if (getifaddrs(&l) != 0) {
		return 1;
	}
	for (i = l; i; i = i->ifa_next) {
		/* Wi-Fi: an en* interface, up, with an IPv4 address that is not the USB link's 10.77/16 */
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strncmp(i->ifa_name, "en", 2) == 0 &&
		    (i->ifa_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)) {
			const uint8_t *b = (const uint8_t *)&((struct sockaddr_in *)i->ifa_addr)->sin_addr;
			if (!(b[0] == 10 && b[1] == 77) && !(b[0] == 169 && b[1] == 254)) {
				up = 1;
			}
		}
	}
	freeifaddrs(l);
	return up;
}

static CFStringRef
ip_cf(const uint8_t *b)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("%u.%u.%u.%u"), b[0], b[1], b[2], b[3]);
}

static void
cell_service(const char *ifname, const uint8_t *c, int on)
{
	static SCDynamicStoreRef st;
	CFStringRef k4 = CFSTR("State:/Network/Service/hakios-cellular/IPv4"), kd = CFSTR("State:/Network/Service/hakios-cellular/DNS");
	const char *half[2] = { "0.0.0.0", "128.0.0.0" };

	for (int h = 0; h < 2; h++) {
		char *r[] = { "/sbin/route", "-q", "-n", on ? "add" : "delete", "-net", (char *)half[h], "-netmask", "128.0.0.0",
			"-interface", (char *)ifname, NULL };
		run_quiet(r);
	}
	if (!st) {
		st = SCDynamicStoreCreate(NULL, CFSTR("hakios-datad"), NULL, NULL);
	}
	if (!st) {
		say("no configd store%s", NULL);
		return;
	}
	if (!on) {
		SCDynamicStoreRemoveValue(st, k4);
		SCDynamicStoreRemoveValue(st, kd);
		return;
	}
	CFStringRef a = ip_cf(c), m = CFSTR("255.255.255.255");
	CFStringRef ifn = CFStringCreateWithCString(NULL, ifname, kCFStringEncodingUTF8);
	CFArrayRef aa = CFArrayCreate(NULL, (const void **)&a, 1, &kCFTypeArrayCallBacks);
	CFArrayRef ma = CFArrayCreate(NULL, (const void **)&m, 1, &kCFTypeArrayCallBacks);
	const void *k[4] = { CFSTR("Addresses"), CFSTR("SubnetMasks"), CFSTR("InterfaceName"), CFSTR("Router") };
	const void *v[4] = { aa, ma, ifn, a };
	CFDictionaryRef d4 = CFDictionaryCreate(NULL, k, v, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFStringRef dns[2];
	int nd = 0;
	if (c[4] | c[5] | c[6] | c[7]) {
		dns[nd++] = ip_cf(c + 4);
	}
	if (c[8] | c[9] | c[10] | c[11]) {
		dns[nd++] = ip_cf(c + 8);
	}
	CFArrayRef da = CFArrayCreate(NULL, (const void **)dns, nd, &kCFTypeArrayCallBacks);
	const void *dk[1] = { CFSTR("ServerAddresses") }, *dv[1] = { da };
	CFDictionaryRef dd = CFDictionaryCreate(NULL, dk, dv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	Boolean ok = SCDynamicStoreSetValue(st, k4, d4) && SCDynamicStoreSetValue(st, kd, dd);
	say(ok ? "cellular is the network now (Wi-Fi down)%s" : "configd refused the cellular service%s", NULL);
	CFRelease(d4); CFRelease(dd); CFRelease(da); CFRelease(aa); CFRelease(ma); CFRelease(ifn); CFRelease(a);
	for (int i = 0; i < nd; i++) {
		CFRelease(dns[i]);
	}
}

static volatile int stop;
static void on_term(int s) { (void)s; stop = 1; }

int
main(int argc, char **argv)
{
	uint8_t c[12], pkt[2048 + 4];
	char ifname[32] = "", a[20];
	int fd;

	if (argc == 3 && strcmp(argv[1], "route") == 0) {
		struct in_addr in;
		if (inet_pton(AF_INET, argv[2], &in) != 1 || read_ifname(ifname, sizeof(ifname)) != 0) {
			return 2;
		}
		return host_route(ifname, (uint8_t *)&in) == 0 ? 0 : 1;
	}
	if (argc == 3 && strcmp(argv[1], "tcpdns") == 0) {
		/* a TCP connect to the carrier's first DNS server (port 53), or to argv[2]:80 when not "carrier" */
		uint8_t cc[12];
		char nm[32];
		unsigned ix;
		struct sockaddr_in t = { .sin_len = sizeof(t), .sin_family = AF_INET };
		if (conf(cc) != 0 || read_ifname(nm, sizeof(nm)) != 0 || (ix = if_nametoindex(nm)) == 0) {
			return 2;
		}
		if (strcmp(argv[2], "carrier") == 0) {
			memcpy(&t.sin_addr, cc + 4, 4);
			t.sin_port = htons(53);
		} else {
			inet_pton(AF_INET, argv[2], &t.sin_addr);
			host_route(nm, (uint8_t *)&t.sin_addr);
			t.sin_port = htons(80);
		}
		int so = socket(AF_INET, SOCK_STREAM, 0);
		setsockopt(so, IPPROTO_IP, IP_BOUND_IF, &ix, sizeof(ix));
		fcntl(so, F_SETFL, O_NONBLOCK);
		connect(so, (struct sockaddr *)&t, sizeof(t));
		struct pollfd pw = { so, POLLOUT, 0 };
		int r = poll(&pw, 1, 10000), err = 0;
		socklen_t el = sizeof(err);
		getsockopt(so, SOL_SOCKET, SO_ERROR, &err, &el);
		printf("tcp connect: %s (error %d)\n", r > 0 && err == 0 ? "OK" : r == 0 ? "timed out" : "failed", err);
		return 0;
	}
	if (argc == 4 && strcmp(argv[1], "resolve") == 0 && strcmp(argv[2], "-6") == 0) {
		uint8_t ip[4];
		int count = 0;
		qtype = 28;
		int r = resolve(argv[3], ip, &count);
		printf("AAAA: result %d, %d answers, %u IPv6 addresses\n", r, count, aaaa_count);
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "systest") == 0) {
		/* the system's own resolver and routing (what apps get): counts and results only */
		struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL, *ai;
		int g = getaddrinfo(argv[2], "80", &hints, &res), n = 0, ok = -1;
		for (ai = res; ai; ai = ai->ai_next) {
			n++;
		}
		if (res) {
			int s2 = socket(AF_INET, SOCK_STREAM, 0);
			struct timeval tv = { 15, 0 };
			setsockopt(s2, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			ok = connect(s2, res->ai_addr, res->ai_addrlen) == 0 ? 0 : errno;
			close(s2);
			freeaddrinfo(res);
		}
		printf("system resolver: %d (%d answers); tcp connect: %s (%d)\n", g, n, ok == 0 ? "OK" : "failed", ok);
		return 0;
	}
	if (argc >= 5 && strcmp(argv[1], "resolve") == 0 && strcmp(argv[2], "-s") == 0) {
		dns_override = argv[3];
		uint8_t ip[4];
		int count = 0, r = resolve(argv[4], ip, &count);
		printf("resolve via the given server: result %d, %d answers\n", r, count);
		return 0;
	}
	if (argc >= 3 && strcmp(argv[1], "resolve") == 0) {
		uint8_t ip[4];
		int count = 0, r = resolve(argv[argc - 1], ip, &count);
		if (argc == 4 && strcmp(argv[2], "-p") == 0 && r == 0) {
			printf("%u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
		} else {
			printf("resolve: result %d, %d answers\n", r, count);
		}
		return r == 0 ? 0 : 1;
	}
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	say("started; waiting for the internet bearer%s", NULL);
	while (!stop && conf(c) != 0) {
		sleep(3);
	}
	if (stop) {
		return 0;
	}
	fd = utun_open(ifname, sizeof(ifname));
	if (fd < 0) {
		say("no utun: %s", strerror(errno));
		return 1;
	}
	snprintf(a, sizeof(a), "%u.%u.%u.%u", c[0], c[1], c[2], c[3]);
	{
		char *cfg[] = { "/sbin/ifconfig", ifname, "inet", a, a, "netmask", "255.255.255.255", "mtu", "1400", "up", NULL };
		if (run_quiet(cfg) != 0) {
			say("ifconfig of %s failed", ifname);
		}
	}
	memset(a, 0, sizeof(a));
	host_route(ifname, c + 4);
	if (c[8] | c[9] | c[10] | c[11]) {
		host_route(ifname, c + 8);
	}
	{
		FILE *f = fopen("/var/run/hakios-data.if", "w");
		if (f) {
			fprintf(f, "%s\n", ifname);
			fclose(f);
		}
	}
	say("up on %s (host routes only)", ifname);
	unsigned idle = 0;
	int cell_on = 0;
	time_t next_look = 0;
	while (!stop) {
		struct pollfd pf = { fd, POLLIN, 0 };
		int moved = 0;

		if (time(NULL) >= next_look) {
			int want = (!wifi_up() || access("/var/run/hakios-cellnet.force", F_OK) == 0) && access("/var/mobile/hakios-cellnet.off", F_OK) != 0;
			next_look = time(NULL) + 3;
			if (want != cell_on) {
				cell_service(ifname, c, want);
				cell_on = want;
				if (!want) {
					say("Wi-Fi is back: cellular for the MMS and DNS hosts only%s", NULL);
				}
			}
		}

		poll(&pf, 1, idle > 200 ? 20 : 4);
		/* out: utun -> modem (4-byte family head dropped) */
		for (;;) {
			ssize_t n = read(fd, pkt, sizeof(pkt));
			if (n <= 4) {
				break;
			}
			check_out(pkt + 4, (size_t)n - 4, c);
			if ((pkt[4] >> 4) == 4 && (pkt[10] & 0x40) && access("/var/run/hakios-data.nodf", F_OK) == 0) {
				/* (a test: Don't Fragment cleared, the header's sum made again) */
				uint8_t *ip = pkt + 4;
				size_t ihl = (size_t)(ip[0] & 15) * 4;
				ip[6] &= (uint8_t)~0x40;
				ip[10] = ip[11] = 0;
				unsigned sm = ~csum(ip, ihl, 0) & 0xffff;
				ip[10] = (uint8_t)(sm >> 8);
				ip[11] = (uint8_t)sm;
			}
			if (sysctlbyname("kern.hakios.modem_data_tx", NULL, NULL, pkt + 4, (size_t)n - 4) != 0) {
				static unsigned fails;
				char e[48];
				if (fails++ < 20) {
					snprintf(e, sizeof(e), "%d (%zd bytes)", errno, n - 4);
					say("send to the modem failed: errno %s", e);
				}
			}
			moved++;
		}
		/* in: modem -> utun */
		for (;;) {
			size_t n = 2048;
			if (sysctlbyname("kern.hakios.modem_data_rx", pkt + 4, &n, NULL, 0) != 0 || n == 0) {
				break;
			}
			uint32_t fam = htonl((pkt[4] >> 4) == 6 ? AF_INET6 : AF_INET);
			memcpy(pkt, &fam, 4);
			write(fd, pkt, n + 4);
			moved++;
		}
		idle = moved ? 0 : idle + 1;
	}
	if (cell_on) {
		cell_service(ifname, c, 0);
	}
	unlink("/var/run/hakios-data.if");
	say("stopped%s", NULL);
	return 0;
}
