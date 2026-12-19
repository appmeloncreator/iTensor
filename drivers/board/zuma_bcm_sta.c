/*
 * HakiOS: the BCM4390's station side (included by zuma_pcie.c, after its message rings: step 14, zpcie=14).
 *
 * A FullMAC chip: the firmware scans, joins and does the WPA2 handshake itself (its own supplicant, "sup_wpa"), and
 * hands Ethernet frames both ways. What is here:
 *   - the station operations of sys/board/sta.h (power, scan, heard, join, leave, state, channels), which is what
 *     Darwin's Apple80211 side and the kernel's standing network ask through;
 *   - a network link (sys/board/net.h): frames out on a flow ring the firmware is asked to create at the first frame,
 *     frames in from the rx post / rx completion rings;
 *   - one thread that polls the completion rings (no interrupt is wired).
 * Message layouts are Google's GPL bcmdhd (bcmmsgbuf.h, wlioctl.h); what this firmware family wants of a host (join
 * sequence, ids, flow ring use) was learned from the Pixel 8a port's notes, as facts.
 *
 * Boot-args: zpcie_unit=N the interface (default 1, en1, while the USB cable's network is en0; 0 once it is not).
 */

#include <sys/sysctl.h>

#define ZS_RX_BUFS              1023            /* the rx post ring's 1024 items less one (zuma_pcie.c zp_ring_items) */
#define ZS_RX_BUF               2048
#define ZS_RX_ID                0x100u
#define ZS_TX_BUFS              128
#define ZS_TX_BUF               2048
#define ZS_TX_ID                0x800u
#define ZS_FLOW                 5               /* zp_ring[5]: the flow ring, H2D ring 2 */
#define ZS_FLOW_H2D             2
#define ZS_HEARD_MOST           48

/* (zs_lock: zuma_pcie.c, which every ring access takes) */

static struct {
	bool attached, radio_up, link_up, keyed, net_up, collect;
	int join_status, psk_status, phase, last_error, flow_state;      /* flow: 0 none, 1 asked, 2 ready, -1 refused */
	uint32_t unit, rx_offset, tx_busy[ZS_TX_BUFS / 32];
	volatile uint8_t *rx_va, *tx_va;
	uint64_t rx_pa, tx_pa;
	uint8_t address[6];
	struct hakios_sta_bss bss;
	unsigned heard_n, rx_frames, tx_frames, tx_dropped, tx_done, stale;
	bool lost_pending, link_pending, link_pending_up;
	int join_ver;       /* the firmware's join interface ("join_ver": wl_join_version_v1_t major), -1 not said */
} zs;
static struct hakios_sta_bss *zs_heard;          /* ZS_HEARD_MOST of them */
/* frames taken off the rx ring under zs_lock, handed to the network stack after it is dropped (no lock order to keep) */
#define ZS_RXQ                  32
static uint8_t (*zs_rxq)[HAKIOS_NET_FRAME_MAX + 2];
static uint16_t zs_rxq_len[ZS_RXQ];
static unsigned zs_rxq_n;

static void
zs_rd_doorbell(unsigned ring, uint32_t rd)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	zp_wr(zp_bar0 + ZB_PCIE_CORE + 0x140, 0xdd000000u | ((ring & 0xff) << 16) | (rd & 0xffff));
}

static unsigned
zs_freq(unsigned ch, uint16_t chanspec)
{
	switch (chanspec & 0xc000) {
	case 0x0000: return ch == 14 ? 2484 : 2407 + 5 * ch;    /* 2.4 GHz */
	case 0x8000: return 5950 + 5 * ch;                      /* 6 GHz */
	default: return 5000 + 5 * ch;                          /* 5 GHz */
	}
}

/* a bss_info (wlioctl.h wl_bss_info_t: control channel at 88, IEs at ie_offset 116 / ie_length 120) as sta.h has it */
static void
zs_bss_fill(struct hakios_sta_bss *x, volatile const uint8_t *b, uint32_t blen)
{
	uint32_t ie_off = (uint32_t)(b[116] | b[117] << 8), ie_len = zp_get32(b + 120);
	uint16_t chanspec = (uint16_t)(b[72] | b[73] << 8);

	bzero(x, sizeof(*x));
	for (int i = 0; i < 6; i++) {
		x->bssid[i] = b[8 + i];
	}
	x->ssid_length = b[18] > 32 ? 32 : b[18];
	for (int i = 0; i < x->ssid_length; i++) {
		x->ssid[i] = b[19 + i];
	}
	x->beacon_interval = (uint16_t)(b[14] | b[15] << 8);
	x->capability = (uint16_t)(b[16] | b[17] << 8);
	x->rssi = (int16_t)(b[78] | b[79] << 8);
	x->frequency = (uint16_t)zs_freq(blen > 88 && b[88] != 0 ? b[88] : (chanspec & 0xff), chanspec);
	if (ie_off >= 124 && ie_off < blen) {
		if (ie_len > blen - ie_off) {
			ie_len = blen - ie_off;
		}
		if (ie_len > HAKIOS_STA_ELEMENTS_MOST) {
			ie_len = HAKIOS_STA_ELEMENTS_MOST;
		}
		for (uint32_t i = 0; i < ie_len; i++) {
			x->elements[i] = b[ie_off + i];
		}
		x->elements_length = (uint16_t)ie_len;
	}
}

/* called by zp_scan_result for each access point (with zs_lock held) */
static void
zs_heard_add(volatile const uint8_t *b, uint32_t blen)
{
	struct hakios_sta_bss one;
	unsigned i;

	if (!zs.collect || zs_heard == NULL || blen < 124) {
		return;
	}
	zs_bss_fill(&one, b, blen);
	for (i = 0; i < zs.heard_n; i++) {
		if (memcmp(zs_heard[i].bssid, one.bssid, 6) == 0) {
			if (one.rssi > zs_heard[i].rssi || zs_heard[i].elements_length == 0) {
				zs_heard[i] = one;
			}
			return;
		}
	}
	if (zs.heard_n < ZS_HEARD_MOST) {
		zs_heard[zs.heard_n++] = one;
	}
}

/* the events the station cares about (with zs_lock held: Darwin is told after it is dropped, by zs_tell) */
static void
zs_event(uint32_t type, uint32_t status, uint32_t reason, uint16_t flags)
{
	bool was = zs.link_up && (zs.keyed || zs.bss.capability == 0 || true);

	switch (type) {
	case 0:         /* SET_SSID: 0 joined, 1 failed, 2 no network, 3 timeout */
		zs.join_status = (int)status;
		break;
	case 5: case 6: case 12:        /* deauthenticated, disassociated */
		zs.link_up = zs.keyed = false;
		break;
	case 16:        /* LINK */
		zs.link_up = (flags & 1) != 0;
		if (!zs.link_up) {
			zs.keyed = false;
		}
		break;
	case 46:        /* PSK_SUP: 6 keyed, 7 timeout, 8 failed */
		zs.psk_status = (int)status;
		zs.keyed = status == 6;
		break;
	default:
		return;
	}
	printf("zpcie: station: event %u status %u reason %u flags %#x: link %s%s\n", type, status, reason, flags,
	    zs.link_up ? "up" : "down", zs.keyed ? ", keyed" : "");
	(void)was;
	if (zs.phase == HAKIOS_STA_JOINED && !zs.link_up) {
		zs.phase = HAKIOS_STA_IDLE;
		zs.last_error = ENETRESET;
		zs.lost_pending = true;
	}
}

/* Darwin told what changed, outside zs_lock */
static void
zs_tell(void)
{
	bool lost, link, up;

	lck_mtx_lock(&zs_lock);
	lost = zs.lost_pending;
	link = zs.link_pending;
	up = zs.link_pending_up;
	zs.lost_pending = zs.link_pending = false;
	lck_mtx_unlock(&zs_lock);
	if (link && zs.attached) {
		hakios_net_link_state_unit(zs.unit, up);
	}
	if (lost) {
		hakios_sta_lost(ENETRESET);
	}
}

static void zs_flow_create(const uint8_t *da);
static void zs_flow_delete(void);

/*
 * (zs_lock held) The stack told of the link. The flow ring made the moment frames can pass, not by the first frame (that
 * frame, the first DHCP request, was dropped while the ring was being made: the Pixel 8a port's finding), and deleted
 * when the link goes (a second create of the same ring without a delete is not something the firmware is known to take).
 */
static void
zs_net_state(bool up)
{
	static const uint8_t everyone[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	if (zs.net_up != up) {
		zs.net_up = up;
		zs.link_pending = true;
		zs.link_pending_up = up;
		if (!up && zs.flow_state == 2) {
			zs_flow_delete();
		}
	}
	if (up && zs.flow_state == 0) {
		zs_flow_create(everyone);
	}
}

/* ---- frames ---- */

static void
zs_rx_post(unsigned n)
{
	uint32_t w[8] = { 0x11, ZS_RX_ID + n, (uint32_t)ZS_RX_BUF << 16, 0, 0, 0, 0, 0 };
	uint64_t pa = zs.rx_pa + (uint64_t)n * ZS_RX_BUF;

	w[6] = (uint32_t)pa;
	w[7] = (uint32_t)(pa >> 32);
	(void)zp_submit(1, w);
}

static void
zs_flow_created(int16_t status, uint16_t ring)
{
	zs.flow_state = status == 0 ? 2 : -1;
	printf("zpcie: flow ring %u %s (status %d)\n", ring, status == 0 ? "created" : "REFUSED", status);
}

/* FLOW_RING_DELETE (type 5: the ring's id at +8, a reason at +10): the link gone; a new ring at the next link-up */
static void
zs_flow_delete(void)
{
	uint32_t w[10] = { 0 };

	w[0] = 0x05;
	((uint16_t *)(void *)w)[4] = ZS_FLOW_H2D;
	zs.flow_state = 3;
	(void)zp_submit(ZM_CTRL_SUBMIT, w);
	printf("zpcie: flow ring %u to be deleted (the link is down)\n", ZS_FLOW_H2D);
}

static void zs_flow_create(const uint8_t *da);

static void
zs_flow_deleted(int16_t status, uint16_t ring)
{
	struct zp_ring *r = &zp_ring[ZS_FLOW];

	r->wr = 0;
	zp_put32(r->w_host, 0);
	bzero(zs.tx_busy, sizeof(zs.tx_busy));
	zs.flow_state = 0;
	printf("zpcie: flow ring %u deleted (status %d)\n", ring, status);
	if (zs.net_up) {
		static const uint8_t everyone[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

		zs_flow_create(everyone);
	}
}

static void
zs_flow_create(const uint8_t *da)
{
	struct zp_ring *r = &zp_ring[ZS_FLOW];
	uint32_t w[10] = { 0 };

	w[0] = 0x03;
	memcpy((uint8_t *)w + 8, da, 6);
	memcpy((uint8_t *)w + 14, zs.address, 6);
	((uint8_t *)w)[20] = 0;                         /* tid: best effort */
	((uint16_t *)(void *)w)[11] = ZS_FLOW_H2D;      /* the ring's id, at 22 */
	((uint16_t *)(void *)w)[14] = r->items;         /* 28 */
	((uint16_t *)(void *)w)[15] = r->size;          /* 30 */
	w[8] = (uint32_t)r->pa;
	w[9] = (uint32_t)(r->pa >> 32);
	r->wr = 0;
	zp_put32(r->w_host, 0);
	zs.flow_state = 1;
	(void)zp_submit(ZM_CTRL_SUBMIT, w);
	printf("zpcie: flow ring %u asked for (%u x %u bytes at %#llx)\n", ZS_FLOW_H2D, r->items, r->size, r->pa);
}

static bool
zs_transmit(mbuf_t packet, size_t length)
{
	uint8_t head[14];
	uint32_t w[12] = { 0 };
	unsigned b;
	bool ok = false;
	uint64_t pa;

	if (length < 14 || length > ZS_TX_BUF || mbuf_copydata(packet, 0, 14, head) != 0) {
		return false;
	}
	lck_mtx_lock(&zs_lock);
	if (zs.flow_state == 0 && zs.net_up) {
		zs_flow_create(head);           /* (the first frame waits for the ring: dropped, the stack sends again) */
	}
	if (zs.flow_state != 2) {
		goto out;
	}
	for (b = 0; b < ZS_TX_BUFS && (zs.tx_busy[b / 32] & (1u << (b % 32))); b++) {
	}
	if (b == ZS_TX_BUFS) {
		goto out;
	}
	{
		uint8_t frame[ZS_TX_BUF];
		volatile uint8_t *buf = zs.tx_va + b * ZS_TX_BUF;

		if (mbuf_copydata(packet, 0, length, frame) != 0) {
			goto out;
		}
		for (size_t i = 0; i < length; i += 4) {
			uint32_t v = 0;

			memcpy(&v, frame + i, length - i < 4 ? length - i : 4);
			zp_put32(buf + i, v);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	pa = zs.tx_pa + (uint64_t)b * ZS_TX_BUF + 14;
	w[0] = 0x0f;
	w[1] = ZS_TX_ID + b;
	memcpy((uint8_t *)w + 8, head, 14);
	((uint8_t *)w)[22] = 0x01;                      /* an 802.3 frame, priority 0 */
	((uint8_t *)w)[23] = 1;                         /* one segment */
	w[8] = (uint32_t)pa;
	w[9] = (uint32_t)(pa >> 32);
	w[10] = (uint32_t)(length - 14) << 16;          /* data length at 42 */
	if (!zp_submit(ZS_FLOW, w)) {
		goto out;
	}
	zs.tx_busy[b / 32] |= 1u << (b % 32);
	if (zs.tx_frames < 8) {
		printf("zpcie: station: frame out #%u: to %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x, %zu bytes (buffer %u)\n",
		    zs.tx_frames, head[0], head[1], head[2], head[3], head[4], head[5], head[12], head[13], length, b);
	}
	zs.tx_frames++;
	ok = true;
out:
	if (!ok) {
		if (zs.tx_dropped < 8) {
			printf("zpcie: station: frame out DROPPED (flow %d, net %d, %zu bytes)\n", zs.flow_state, zs.net_up, length);
		}
		zs.tx_dropped++;
	}
	lck_mtx_unlock(&zs_lock);
	return ok;
}

static struct hakios_net_link zs_link = {
	.name = "bcm4390",
	.unit = 1,
	.wireless = false,
	.up = false,
	.transmit = zs_transmit,
	.poll = NULL,
};

/* the tx and rx completion rings (with zs_lock held) */
static unsigned
zs_poll_data(void)
{
	unsigned n = 0;
	struct zp_ring *t = &zp_ring[3], *r = &zp_ring[4];
	uint32_t w = zp_write_index(t);

	while (t->rd != w) {
		volatile uint8_t *m = t->va + t->rd * t->size;
		uint32_t id = zp_get32(m + 4) - ZS_TX_ID;

		if (m[0] == 0) {
			zs.stale++;             /* (cleared below when it was used last: the chip has not written it yet) */
			break;
		}
		if (m[0] == 0x10 && id < ZS_TX_BUFS) {
			zs.tx_done++;
			zs.tx_busy[id / 32] &= ~(1u << (id % 32));
		}
		zp_put32(m, 0);
		t->rd = (t->rd + 1) % t->items;
		n++;
	}
	if (n != 0) {
		zp_put32(t->r_host, t->rd);
		zs_rd_doorbell(3, t->rd);
	}
	w = zp_write_index(r);
	while (r->rd != w && zs_rxq_n < ZS_RXQ) {
		volatile uint8_t *m = r->va + r->rd * r->size;
		uint32_t id = zp_get32(m + 4) - ZS_RX_ID, w8 = zp_get32(m + 8), w12 = zp_get32(m + 12), w16 = zp_get32(m + 16);
		uint32_t len = w12 >> 16, offset = w16 & 0xffff;

		if (m[0] == 0) {
			zs.stale++;
			break;
		}
		if (m[0] == 0x12 && id < ZS_RX_BUFS) {
			if ((w8 & 0xffff) != 0) {
				len = 0;
			}
			if (offset == 0) {
				offset = zs.rx_offset;
			}
			if (len >= 14 && len <= HAKIOS_NET_FRAME_MAX && offset + len <= ZS_RX_BUF && m[1] == 0 && zs.attached) {
				volatile uint8_t *src = zs.rx_va + id * ZS_RX_BUF + offset;

				/*
				 * Only Ethernet frames to the stack: an ethertype of 0x0600 or more at 12. The scan's and the join's 802.11
				 * management frames (behind a 12-byte header of the firmware's) are not (12-13). (A first version dropped
				 * frames by the completion's flags at 18: that dropped every data frame too, the join "failed" without DHCP.)
				 */
				if (((unsigned)src[12] << 8 | src[13]) < 0x0600) {
					static unsigned said;

					if (said++ < 4) {
						printf("zpcie: station: a non-Ethernet frame (flags %#x, type %02x%02x, %u bytes) not handed up\n",
						    w16 >> 16, src[12], src[13], len);
					}
					zs_rx_post(id);
					zp_put32(m, 0);
					r->rd = (r->rd + 1) % r->items;
					n++;
					continue;
				}
				for (uint32_t i = 0; i < len; i++) {
					zs_rxq[zs_rxq_n][i] = src[i];
				}
				zs_rxq_len[zs_rxq_n++] = (uint16_t)len;
				if (zs.rx_frames < 4) {
					printf("zpcie: station: frame in #%u: type %02x%02x, %u bytes\n", zs.rx_frames, src[12], src[13], len);
				}
				zs.rx_frames++;
			}
			else if (zs.rx_frames < 8) {
				printf("zpcie: station: frame in refused: status %#x len %u offset %u if %u\n", w8 & 0xffff, len, offset, m[1]);
			}
			zs_rx_post(id);
		}
		zp_put32(m, 0);
		r->rd = (r->rd + 1) % r->items;
		n++;
	}
	if (r->rd != (zp_get32(r->r_host) % r->items)) {
		zp_put32(r->r_host, r->rd);
		zs_rd_doorbell(4, r->rd);
	}
	return n;
}

/* every 5 s while the link is up: frames given to the chip and not one of them done since the last look */
static void
zs_stalled(void)
{
	static unsigned done_then, out_then, said;

	lck_mtx_lock(&zs_lock);
	if (zs.tx_frames != zs.tx_done && zs.tx_done == done_then && out_then != done_then && said < 3) {
		said++;
		printf("zpcie: station: STALLED: %u frames out, %u done\n", zs.tx_frames, zs.tx_done);
		for (unsigned i = 0; i <= ZM_RINGS; i++) {
			struct zp_ring *r = &zp_ring[i];

			printf("zpcie: station: ring %u: ours w %u r %u, the chip's w %u r %u, of %u\n", i, r->wr, r->rd,
			    zp_get32(r->w_host), zp_get32(r->r_host), r->items);
		}
		zp_why();
	}
	done_then = zs.tx_done;
	out_then = zs.tx_frames;
	lck_mtx_unlock(&zs_lock);
}

static void
zs_thread(__unused void *arg, __unused wait_result_t result)
{
	unsigned idle = 0, busy = 0;
	uint64_t said_at = 0;

	for (;;) {
		unsigned n;

		lck_mtx_lock(&zs_lock);
		zp_poll_control();
		n = zs_poll_data();
		zs_net_state(zs.link_up && (zs.keyed || zs.psk_status < 0));
		lck_mtx_unlock(&zs_lock);
		for (unsigned i = 0; i < zs_rxq_n; i++) {
			hakios_net_input_unit(zs.unit, zs_rxq[i], zs_rxq_len[i]);
		}
		zs_rxq_n = 0;
		zs_tell();
		if (zs.net_up) {
			uint64_t now = mach_absolute_time(), every;

			nanoseconds_to_absolutetime(5ull * NSEC_PER_SEC, &every);
			if (now - said_at >= every) {
				said_at = now;
				printf("zpcie: station: data: flow %d, %u frames out (%u done), %u dropped, %u in, %u stale\n",
				    zs.flow_state, zs.tx_frames, zs.tx_done, zs.tx_dropped, zs.rx_frames, zs.stale);
				zs_stalled();
			}
		}
		/*
		 * Never a spin: after work at most 1 ms, at least every 64 busy rounds a real sleep; idle, from 4 ms up to 20 ms
		 * (the phone burnt a hand on 12-13 with the old loop, which slept only when a round found nothing).
		 */
		if (n != 0) {
			idle = 0;
			if (++busy >= 64) {
				busy = 0;
				static unsigned said;

				if ((said++ & 15) == 0) {
					printf("zpcie: station: 64 busy rounds in a row (last %u completions, %u times)\n", n, said);
				}
				delay_for_interval(4, NSEC_PER_MSEC);
			} else {
				delay_for_interval(1, NSEC_PER_MSEC);
			}
		} else {
			busy = 0;
			idle = idle < 1000 ? idle + 1 : idle;
			delay_for_interval(idle < 250 ? 4 : 20, NSEC_PER_MSEC);
		}
	}
}

/* ---- the station operations ---- */

static int
zs_int(const char *name, uint32_t v)
{
	return zp_iovar_set(name, &v, 4);
}

static int
zs_power(bool on)
{
	int err = zp_ioctl(on ? 2 : 3, NULL, 0, NULL, 0);      /* WLC_UP / WLC_DOWN */

	lck_mtx_lock(&zs_lock);
	zs.radio_up = on && err == 0;
	if (!on) {
		zs.link_up = zs.keyed = false;
		zs.phase = HAKIOS_STA_OFF;
	} else if (err == 0 && zs.phase == HAKIOS_STA_OFF) {
		zs.phase = HAKIOS_STA_IDLE;
	}
	zs_net_state(false);
	lck_mtx_unlock(&zs_lock);
	zs_tell();
	printf("zpcie: station: power %s: %d\n", on ? "on" : "off", err);
	return err == 0 ? 0 : EIO;
}

static int
zs_scan(const struct hakios_sta_scan *what)
{
	uint8_t params[8 + 76 + 2 * 64];
	uint32_t v = 4, nch = 0;
	int32_t m1 = -1, err;

	if (!zs.radio_up) {
		return ENETDOWN;
	}
	bzero(params, sizeof(params));
	memcpy(params, &v, 4);
	params[4] = 1;
	params[6] = 0x35;
	params[8] = 4;
	if (what != NULL && what->ssid_length != 0 && what->ssid_length <= 32) {
		v = what->ssid_length;
		memcpy(params + 8 + 4, &v, 4);
		memcpy(params + 8 + 8, what->ssid, what->ssid_length);
	}
	memset(params + 8 + 40, 0xff, 6);
	params[8 + 46] = 2;
	v = what != NULL && what->passive ? 1 : 0;
	memcpy(params + 8 + 48, &v, 4);
	for (unsigned k = 56; k < 72; k += 4) {
		memcpy(params + 8 + k, &m1, 4);
	}
	if (what != NULL && what->dwell_ms != 0) {
		v = what->dwell_ms;
		memcpy(params + 8 + (what->passive ? 64 : 60), &v, 4);
	}
	for (unsigned i = 0; what != NULL && i < what->frequency_count && i < 64; i++) {
		unsigned f = what->frequencies[i], ch;
		uint16_t cs;

		if (f >= 2412 && f <= 2484) {
			ch = f == 2484 ? 14 : (f - 2407) / 5;
			cs = (uint16_t)(0x0000 | 0x1000 | ch);  /* 2.4 GHz, 20 MHz */
		} else if (f >= 5955) {
			ch = (f - 5950) / 5;
			cs = (uint16_t)(0x8000 | 0x1000 | ch);
		} else {
			ch = (f - 5000) / 5;
			cs = (uint16_t)(0xc000 | 0x1000 | ch);
		}
		memcpy(params + 8 + 76 + 2 * nch, &cs, 2);
		nch++;
	}
	memcpy(params + 8 + 72, &nch, 4);
	params[10] = 76;
	lck_mtx_lock(&zs_lock);
	zs.heard_n = 0;
	zs.collect = true;
	zp_scan_done = false;
	zs.phase = zs.phase == HAKIOS_STA_IDLE ? HAKIOS_STA_SCANNING : zs.phase;
	lck_mtx_unlock(&zs_lock);
	err = zp_iovar_set("escan", params, 8 + 76 + 2 * nch);
	for (int ms = 0; err == 0 && ms < 15000 && !zp_scan_done; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	lck_mtx_lock(&zs_lock);
	zs.collect = false;
	if (zs.phase == HAKIOS_STA_SCANNING) {
		zs.phase = HAKIOS_STA_IDLE;
	}
	lck_mtx_unlock(&zs_lock);
	printf("zpcie: station: scan: %d, %u access points\n", err, zs.heard_n);
	return err == 0 ? 0 : EIO;
}

static void
zs_heard_each(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	for (unsigned i = 0; i < zs.heard_n && zs_heard != NULL; i++) {
		each(&zs_heard[i], context);
	}
}

static int
zs_join(const struct hakios_sta_join *j)
{
	uint8_t pmk[262], params[64];
	uint32_t params_len;
	bool psk = j->security == HAKIOS_STA_WPA2_PSK, any = true;
	int err, result;
	uint64_t t0;

	if (!zs.radio_up) {
		return ENETDOWN;
	}
	if (j->ssid_length == 0 || j->ssid_length > 32) {
		return EINVAL;
	}
	for (int i = 0; i < 6; i++) {
		any = any && j->bssid[i] == 0;
	}
	if (zs.link_up) {
		(void)zp_ioctl(52, NULL, 0, NULL, 0);   /* WLC_DISASSOC */
	}
	lck_mtx_lock(&zs_lock);
	zs.phase = HAKIOS_STA_JOINING;
	bzero(&zs.bss, sizeof(zs.bss));
	memcpy(zs.bss.ssid, j->ssid, j->ssid_length);
	zs.bss.ssid_length = j->ssid_length;
	for (unsigned i = 0; i < zs.heard_n; i++) {
		if (zs_heard[i].ssid_length == j->ssid_length && memcmp(zs_heard[i].ssid, j->ssid, j->ssid_length) == 0 &&
		    (any || memcmp(zs_heard[i].bssid, j->bssid, 6) == 0)) {
			zs.bss = zs_heard[i];
			break;
		}
	}
	lck_mtx_unlock(&zs_lock);
	{
		int e1 = zs_int("wpa_auth", psk ? 0x80 : 0), e2 = zs_int("auth", 0), e3 = zs_int("wsec", psk ? 4 : 0),
		    e4 = zs_int("sup_wpa", psk ? 1 : 0);

		printf("zpcie: station: join security: wpa_auth %d, auth %d, wsec %d, sup_wpa %d\n", e1, e2, e3, e4);
		err = e1 | e2 | e3 | e4;
	}
	if (err == 0 && psk) {
		/* wsec_pmk_t: key length, flags (1: a passphrase the firmware hashes with the name; 0: the 32-byte PMK) */
		uint16_t len, flags;

		bzero(pmk, sizeof(pmk));
		if (j->passphrase_length >= 8 && j->passphrase_length <= 63) {
			len = j->passphrase_length;
			flags = 1;
			memcpy(pmk + 4, j->passphrase, j->passphrase_length);
		} else {
			len = 32;
			flags = 0;
			memcpy(pmk + 4, j->pmk, 32);
		}
		memcpy(pmk, &len, 2);
		memcpy(pmk + 2, &flags, 2);
		err = zp_ioctl(268, pmk, sizeof(pmk), NULL, 0);        /* WLC_SET_WSEC_PMK */
		printf("zpcie: station: WLC_SET_WSEC_PMK (%s): %d\n", flags ? "a passphrase" : "a PMK", err);
		bzero(pmk, sizeof(pmk));
		for (uint32_t i = 0; i < sizeof(pmk); i += 4) {
			zp_put32(zp_ioc_va + i, 0);     /* (the key not left in the request buffer) */
		}
	}
	if (err != 0) {
		zs.phase = HAKIOS_STA_IDLE;
		zs.last_error = EIO;
		return EIO;
	}
	/*
	 * wl_join_params_t, by the firmware's join_ver (wlioctl.h): the name (wlc_ssid_t, 36), then the assoc params --
	 * v0: bssid 36, bssid_cnt 42, chanspec_num 44 (48); v1: version 36, flags 38, bssid 40, bssid_cnt 46, chanspec_num 48
	 * (52); v2: + ML scan params 48, chanspec_num 52 (56); v3: + MLD address 48, pad, chanspec_num 56 (60). chanspec_num
	 * 0: every channel.
	 */
	bzero(params, sizeof(params));
	{
		uint32_t l = j->ssid_length;
		unsigned at_bssid = 36;

		memcpy(params, &l, 4);
		memcpy(params + 4, j->ssid, j->ssid_length);
		switch (zs.join_ver) {
		case 1: params_len = 52; break;
		case 2: params_len = 56; break;
		case 3: params_len = 60; break;
		default: params_len = 48; break;
		}
		if (zs.join_ver >= 1 && zs.join_ver <= 3) {
			uint16_t v = (uint16_t)zs.join_ver, fl = any ? 0 : 0x0001;      /* ASSOC_HINT_BSSID_PRESENT */

			memcpy(params + 36, &v, 2);
			memcpy(params + 38, &fl, 2);
			at_bssid = 40;
		}
		if (any) {
			memset(params + at_bssid, 0xff, 6);
		} else {
			memcpy(params + at_bssid, j->bssid, 6);
		}
	}
	printf("zpcie: station: join params v%d, %u bytes\n", zs.join_ver, params_len);
	lck_mtx_lock(&zs_lock);
	zs.join_status = zs.psk_status = -1;
	zs.link_up = zs.keyed = false;
	lck_mtx_unlock(&zs_lock);
	t0 = mach_absolute_time();
	err = zp_ioctl(26, params, params_len, NULL, 0);    /* WLC_SET_SSID */
	if (err != 0) {
		zs.phase = HAKIOS_STA_IDLE;
		zs.last_error = EIO;
		return EIO;
	}
	for (int ms = 0; ms < 20000; ms += 10) {
		if ((psk && zs.keyed) || (!psk && zs.link_up && zs.join_status == 0) || zs.join_status > 0 ||
		    (psk && zs.psk_status >= 7)) {
			break;
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if ((psk && zs.keyed) || (!psk && zs.link_up && zs.join_status == 0)) {
		result = 0;
	} else if (zs.join_status == 2) {
		result = ENOENT;
	} else if (zs.join_status == 0 && psk) {
		result = EAUTH;                         /* associated, the handshake never ended: the passphrase */
	} else if (zs.join_status == 3 || zs.join_status < 0) {
		result = ETIMEDOUT;
	} else {
		result = EIO;
	}
	if (result != 0) {
		(void)zp_ioctl(52, NULL, 0, NULL, 0);
		zs.phase = HAKIOS_STA_IDLE;
		zs.last_error = result;
	} else {
		uint8_t bssid[6] = { 0 };

		(void)zp_ioctl(23, NULL, 0, bssid, 6);  /* WLC_GET_BSSID */
		lck_mtx_lock(&zs_lock);
		memcpy(zs.bss.bssid, bssid, 6);
		for (unsigned i = 0; i < zs.heard_n; i++) {
			if (memcmp(zs_heard[i].bssid, bssid, 6) == 0) {
				zs.bss = zs_heard[i];
			}
		}
		zs.last_error = 0;
		zs.phase = HAKIOS_STA_JOINED;
		lck_mtx_unlock(&zs_lock);
	}
	{
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		printf("zpcie: station: join (%s, a name of %u bytes) after %llu ms: %d (set SSID %d, link %s, supplicant %d), "
		    "%u MHz\n", psk ? "WPA2-PSK" : "open", j->ssid_length, ns / 1000000, result, zs.join_status,
		    zs.link_up ? "up" : "down", zs.psk_status, zs.bss.frequency);
	}
	return result;
}

static int
zs_leave(void)
{
	int err = zp_ioctl(52, NULL, 0, NULL, 0);       /* WLC_DISASSOC */

	lck_mtx_lock(&zs_lock);
	zs.link_up = zs.keyed = false;
	zs.phase = zs.radio_up ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF;
	zs_net_state(false);
	lck_mtx_unlock(&zs_lock);
	zs_tell();
	return err == 0 ? 0 : EIO;
}

static void
zs_state(struct hakios_sta_state *st)
{
	bzero(st, sizeof(*st));
	st->phase = (enum hakios_sta_phase)zs.phase;
	st->bss = zs.bss;
	st->last_error = zs.last_error;
	st->country[0] = 'U';
	st->country[1] = 'S';
}

static unsigned
zs_channels(struct hakios_sta_channel *c, unsigned most)
{
	static const uint8_t five[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136,
		                        140, 144, 149, 153, 157, 161, 165 };
	unsigned n = 0;

	for (unsigned ch = 1; ch <= 11 && n < most; ch++, n++) {
		c[n].frequency = (uint16_t)(2407 + 5 * ch);
		c[n].flags = 0;
	}
	for (unsigned i = 0; i < sizeof(five) && n < most; i++, n++) {
		c[n].frequency = (uint16_t)(5000 + 5 * five[i]);
		c[n].flags = five[i] >= 52 && five[i] <= 144 ? (HAKIOS_STA_CHANNEL_PASSIVE | HAKIOS_STA_CHANNEL_RADAR) : 0;
	}
	return n;
}

static struct hakios_sta_ops zs_ops = {
	.power = zs_power,
	.scan = zs_scan,
	.heard = zs_heard_each,
	.join = zs_join,
	.leave = zs_leave,
	.state = zs_state,
	.channels = zs_channels,
	.quality = NULL,
};

/* kern.hakios.wl_iovar="name" reads, "name=value" sets one 32-bit setting of the firmware; the answer is read back (root) */
static char zs_iovar_said[96];
static int
zs_iovar_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char in[64] = { 0 }, *eq;
	uint32_t v = 0;
	int err, e;

	err = SYSCTL_OUT(req, zs_iovar_said, strlen(zs_iovar_said) + 1);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (req->newlen >= sizeof(in) || !zs.attached) {
		return EINVAL;
	}
	if ((err = SYSCTL_IN(req, in, req->newlen)) != 0) {
		return err;
	}
	eq = strchr(in, '=');
	if (eq != NULL) {
		*eq = 0;
		v = (uint32_t)strtoul(eq + 1, NULL, 0);
		e = zs_int(in, v);
	} else {
		e = zp_iovar_get(in, &v, 4);
	}
	snprintf(zs_iovar_said, sizeof(zs_iovar_said), "%s %s %#x: %d", in, eq != NULL ? "set to" : "is", v, e);
	return 0;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, wl_iovar, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, zs_iovar_sysctl, "A",
    "a setting of the Wi-Fi firmware");

/* step 14: after the rings (and WLC_UP): the address, the rx buffers, the flow ring's memory, the thread, attached */
static void
zs_start(uint32_t shared)
{
	struct zp_ring *f = &zp_ring[ZS_FLOW];
	uint32_t unit = 1, asked;
	thread_t thread;
	DTEntry chosen;
	const void *value = NULL;
	unsigned size = 0;
	uint8_t mask_ext[4 + 24] = { 1, 1, 24, 0 };
	static const uint8_t wanted[] = { 0, 3, 5, 6, 7, 12, 16, 46, 69 };

	(void)PE_parse_boot_argn("zpcie_unit", &unit, sizeof(unit));
	zs.unit = unit < HAKIOS_NET_UNITS ? unit : 1;
	zs.rx_offset = zp_mem_rd(shared + 36);
	zs_heard = kalloc_data(sizeof(struct hakios_sta_bss) * ZS_HEARD_MOST, Z_WAITOK | Z_ZERO);
	zs_rxq = kalloc_data(sizeof(*zs_rxq) * ZS_RXQ, Z_WAITOK | Z_ZERO);
	zs.rx_va = zp_dma(ZS_RX_BUFS * ZS_RX_BUF, &zs.rx_pa);
	zs.tx_va = zp_dma(ZS_TX_BUFS * ZS_TX_BUF, &zs.tx_pa);
	f->items = 512;
	f->size = 48;
	f->va = zp_dma((uint32_t)f->items * f->size, &f->pa);
	f->w_host = zp_idx_va[0] + 4 * ZS_FLOW_H2D;
	f->r_host = zp_idx_va[1] + 4 * ZS_FLOW_H2D;
	if (zs_heard == NULL || zs_rxq == NULL || zs.rx_va == NULL || zs.tx_va == NULL || f->va == NULL) {
		printf("zpcie: station: no memory\n");
		return;
	}
	/* the address iBoot's /chosen gives the phone (what MobileGestalt has), set before the radio comes up; else the chip's */
	(void)zp_ioctl(3, NULL, 0, NULL, 0);    /* WLC_DOWN */
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-wifi0", &value, &size) == kSuccess && size >= 6) {
		printf("zpcie: station: cur_etheraddr from /chosen: %d\n", zp_iovar_set("cur_etheraddr", value, 6));
	}
	(void)zp_iovar_get("cur_etheraddr", zs.address, 6);
	for (unsigned i = 0; i < sizeof(wanted); i++) {
		mask_ext[4 + wanted[i] / 8] |= (uint8_t)(1u << (wanted[i] % 8));
	}
	(void)zp_iovar_set("event_msgs_ext", mask_ext, sizeof(mask_ext));
	(void)zs_int("mpc", 0);
	{
		/* wl_join_version_v1_t: version, length, join_ver_major (u16 at 4); not said: the unversioned layout */
		uint8_t jv[8] = { 0 };
		int e = zp_iovar_get("join_ver", jv, sizeof(jv));

		zs.join_ver = e == 0 ? (int)(jv[4] | jv[5] << 8) : -1;
		printf("zpcie: station: join_ver %d (%d: %02x %02x %02x %02x %02x %02x)\n", zs.join_ver, e, jv[0], jv[1], jv[2], jv[3],
		    jv[4], jv[5]);
	}
	(void)zp_ioctl(20, &(uint32_t){ 1 }, 4, NULL, 0);      /* WLC_SET_INFRA: infrastructure */
	{
		/*
		 * No A-MSDUs sent (zpcie_amsdu=1 leaves them on): with them the firmware stops itself in the middle of an upload, at
		 * a check of its own on how many pieces one transmission has (12-19: 1.3 MB out, trap 4 at 0x3e6e2a).
		 */
		uint32_t amsdu = 0, is = 0;

		(void)PE_parse_boot_argn("zpcie_amsdu", &amsdu, sizeof(amsdu));
		if (amsdu == 0) {
			int e = zs_int("amsdu", 0), e2 = zs_int("amsdu_tx", 0), g = zp_iovar_get("amsdu", &is, 4);

			printf("zpcie: station: amsdu off: %d, amsdu_tx off: %d; amsdu reads %u (%d)\n", e, e2, is, g);
		}
	}
	zs.radio_up = zp_ioctl(2, NULL, 0, NULL, 0) == 0;
	zs.phase = zs.radio_up ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF;
	asked = zp_mem_rd(shared + 32) >> 16;
	lck_mtx_lock(&zs_lock);
	for (unsigned n = 0; n < ZS_RX_BUFS; n++) {
		zs_rx_post(n);
	}
	lck_mtx_unlock(&zs_lock);
	printf("zpcie: station: address %02x:%02x:%02x:%02x:%02x:%02x, radio %s, rx offset %u, %u rx buffers posted (the "
	    "firmware asks for %u)\n", zs.address[0], zs.address[1], zs.address[2], zs.address[3], zs.address[4], zs.address[5],
	    zs.radio_up ? "up" : "DOWN", zs.rx_offset, ZS_RX_BUFS, asked);
	if (kernel_thread_start(zs_thread, NULL, &thread) != KERN_SUCCESS) {
		return;
	}
	thread_deallocate(thread);
	memcpy(zs_link.address, zs.address, 6);
	memcpy(zs_ops.address, zs.address, 6);
	zs_link.unit = zs.unit;
	zs_link.wireless = zs.unit == 0;
	zs.attached = hakios_net_attach(&zs_link);
	printf("zpcie: station: en%u %s\n", zs.unit, zs.attached ? "attached" : "NOT attached");
	hakios_sta_attach(&zs_ops);
}
