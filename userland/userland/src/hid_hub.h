/*
 * The compass and the proximity sensor of a phone whose sensor hub has them (drivers/board/zuma_aoc.c, usf=2), given to
 * Darwin as an iPhone's are: two more HID services, beside the orientation's (hid_orientation.h) and the
 * accelerometer's (hid_motion.h), what they are and say as src/inject.c's motion part found it on iOS 26.
 *
 *   the compass    {0xff00, 0x0a}: events made by IOHIDEventCreateCompassEvent, the field in microtesla on Darwin's
 *                  axes (Android's: x right, y up, z out of the screen), less what the phone's own magnets add (some
 *                  46 uT on a Pixel 9 Pro, more than the earth's field): an iPhone's motion processor takes that off
 *                  before locationd sees it, and locationd passes on what it is given (seen 12-18: its x y z the raw
 *                  ones, the heading false, the accuracy -1). Worked out here: see struct compass_calibration.
 *                  Sent only while a client asks ("ReportInterval").
 *                  The kernel says its latest in hw.sensors.compass: number, time (mach_absolute_time), nanotesla x 3.
 *   the proximity  {0xff00, 0x08}, at the top of the display ("Placement" 1): backboardd switches it with
 *                  "DetectionMode" (0 off) and is sent an event when near or far changes, and at once when it switches
 *                  it on. The kernel says it in hw.sensors.proximity: -1 not known, 0 far, 1 near.
 *
 * The proximity service comes only after the orientation's and the accelerometer's are taken: SpringBoard's pocket
 * detection starts CoreMotion's orientation as soon as it sees one, and CoreMotion without the other two calls a NULL
 * (inject.c, ssc_motion_start).
 */
#ifndef HAKIOS_HID_HUB_H
#define HAKIOS_HID_HUB_H

/* (HID_USAGE_COMPASS, HID_USAGE_PROXIMITY, PROXIMITY_NEAR, keep_last(): inject.c) */
#define COMPASS_LOOK_MS         5       /* ... and for a new sample, while somebody does: the hub then says one every 10 ms,
                                           and locationd smooths the heading by their number, not their age */
#define HUB_IDLE_MS             250     /* how often it is looked whether anybody asks, while nobody does */
#define HUB_PROXIMITY_MS        50

typedef IOHIDEventRef (*proximity_event_fn)(CFAllocatorRef allocator, uint64_t time, uint32_t mask, uint32_t options);

/*
 * The phone's own field, found as the phone is turned: the readings lie on a sphere whose radius is the earth's field
 * and whose centre is the phone's. The last COMPASS_KEPT readings at least COMPASS_STEP apart are kept; every fifth, a
 * sphere is fitted to the last 40, 80 and all of them (least squares, three times: each without those further off the one
 * before than twice the mean error) and the first good one's centre taken: turned far enough on every axis, the radius one
 * the earth has, the error very small beside it (beside a computer or steel it is not). The centre is kept in a file, for
 * the next start.
 */
#define COMPASS_KEPT            200     /* (60 were a few seconds of turning: the centre went with every radiator) */
#define COMPASS_STEP            5.0     /* uT */
#define COMPASS_GOOD            0.035   /* the mean error of a good sphere, of its radius */
#define COMPASS_TURNED          1.2     /* how far it was turned on every axis, of its radius (2: all the way round) */
#define COMPASS_SAME            0.07    /* a field as strong as the last centre's, to this part of it: the earth's is, a room's
                                           with steel and a computer is not (12-18: 32 to 41 uT for 46, 4 to 8 uT off) */
#define COMPASS_STRANGE         200     /* ... but this many good fits that are not, one after another: another place */
#define COMPASS_FILE            "/var/mobile/Library/Preferences/org.hakios.compass.txt"

struct compass_calibration {
	double kept[COMPASS_KEPT][3], centre[3], radius, error;
	unsigned count;                 /* readings ever kept: the next one's place is count % COMPASS_KEPT */
	unsigned fits;                  /* good fits taken */
	unsigned strange;               /* good ones not taken since: the field was not as strong as the last one's */
	bool known;
};

/* The sphere through the N first readings of C whose USE is set. False: they do not say one. */
static bool
compass_fit(const struct compass_calibration *c, const bool *use, unsigned n, double centre[3], double *radius)
{
	double m[4][5] = { { 0 } }, square;

	for (unsigned i = 0; i < n; i++) {
		const double *p = c->kept[i];
		double row[4] = { 2 * p[0], 2 * p[1], 2 * p[2], 1 }, value = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];

		for (unsigned a = 0; use[i] && a < 4; a++) {
			for (unsigned b = 0; b < 4; b++) {
				m[a][b] += row[a] * row[b];
			}
			m[a][4] += row[a] * value;
		}
	}
	for (unsigned a = 0; a < 4; a++) {
		unsigned best = a;

		for (unsigned b = a + 1; b < 4; b++) {
			best = fabs(m[b][a]) > fabs(m[best][a]) ? b : best;
		}
		if (fabs(m[best][a]) < 1e-6) {
			return false;
		}
		for (unsigned k = 0; k < 5; k++) {
			double other = m[a][k];

			m[a][k] = m[best][k];
			m[best][k] = other;
		}
		for (unsigned b = 0; b < 4; b++) {
			double factor = m[b][a] / m[a][a];

			for (unsigned k = a; b != a && k < 5; k++) {
				m[b][k] -= factor * m[a][k];
			}
		}
	}
	for (unsigned a = 0; a < 3; a++) {
		centre[a] = m[a][4] / m[a][a];
	}
	square = m[3][4] / m[3][3] + centre[0] * centre[0] + centre[1] * centre[1] + centre[2] * centre[2];
	*radius = square > 0 ? sqrt(square) : 0;
	return square > 0;
}

/* The sphere through the last WANTED readings, without those far off it. False: they do not say a good one. */
static bool
compass_try(const struct compass_calibration *c, unsigned wanted, double centre[3], double *radius, double *mean)
{
	unsigned n = c->count < COMPASS_KEPT ? c->count : COMPASS_KEPT, taken = 0;
	double error = 0, off[COMPASS_KEPT];
	bool use[COMPASS_KEPT];

	for (unsigned i = 0; i < n; i++) {
		unsigned age = (c->count - 1 - i) % COMPASS_KEPT;       /* (the place of the newest: (count - 1) % KEPT) */

		use[i] = age < wanted;
	}
	for (int pass = 0; pass < 3; pass++) {
		if (!compass_fit(c, use, n, centre, radius)) {
			return false;
		}
		error = 0;
		taken = 0;
		for (unsigned i = 0; i < n; i++) {
			double x = c->kept[i][0] - centre[0], y = c->kept[i][1] - centre[1], z = c->kept[i][2] - centre[2];

			off[i] = fabs(sqrt(x * x + y * y + z * z) - *radius);
			if (use[i]) {
				error += off[i] * off[i];
				taken++;
			}
		}
		error = sqrt(error / (taken ? taken : 1));
		for (unsigned i = 0; pass < 2 && i < n; i++) {
			use[i] = use[i] && off[i] <= 2 * error + 1e-9;
		}
	}
	*mean = error;
	if (*radius < 25 || *radius > 65 || error > COMPASS_GOOD * *radius || taken < 20) {
		return false;
	}
	for (unsigned a = 0; a < 3; a++) {
		double low = 1e9, high = -1e9;

		for (unsigned i = 0; i < n; i++) {
			low = use[i] && c->kept[i][a] < low ? c->kept[i][a] : low;
			high = use[i] && c->kept[i][a] > high ? c->kept[i][a] : high;
		}
		if (high - low < COMPASS_TURNED * *radius) {
			return false;
		}
	}
	return true;
}

/* One more reading (uT). True: the centre is a new one. */
static bool
compass_learn(struct compass_calibration *c, const double p[3])
{
	static const unsigned windows[3] = { 40, 80, COMPASS_KEPT };
	double centre[3], radius = 0, error = 0;
	bool good = false;

	if (c->count > 0) {
		const double *last = c->kept[(c->count - 1) % COMPASS_KEPT];
		double x = p[0] - last[0], y = p[1] - last[1], z = p[2] - last[2];

		if (x * x + y * y + z * z < COMPASS_STEP * COMPASS_STEP) {
			return false;
		}
	}
	memcpy(c->kept[c->count++ % COMPASS_KEPT], p, sizeof(c->kept[0]));
	if (c->count < 25 || c->count % 5 != 0) {
		return false;
	}
	for (unsigned w = 0; w < 3 && !good; w++) {
		good = compass_try(c, windows[w], centre, &radius, &error);
	}
	if (!good) {
		return false;
	}
	if (c->known && fabs(radius - c->radius) > COMPASS_SAME * c->radius && ++c->strange < COMPASS_STRANGE) {
		return false;
	}
	if (c->strange < COMPASS_STRANGE && c->known) {
		radius = c->radius + 0.1 * (radius - c->radius);        /* (not walked down by a fit at the edge each time) */
	}
	c->strange = 0;
	for (unsigned a = 0; a < 3; a++) {
		/* (the first as it is, the later ones by steps: no leap of the needle) */
		c->centre[a] = c->known ? c->centre[a] + 0.3 * (centre[a] - c->centre[a]) : centre[a];
	}
	c->radius = radius;
	c->error = error;
	c->known = true;
	c->fits++;
	return true;
}

static void
compass_file(struct compass_calibration *c, bool save)
{
	FILE *f = fopen(COMPASS_FILE, save ? "w" : "r");
	double p[3], r, e;

	if (f == NULL) {
		return;
	}
	if (save) {
		fprintf(f, "%.2f %.2f %.2f %.2f %.2f %u\n", c->centre[0], c->centre[1], c->centre[2], c->radius, c->error, c->fits);
	} else if (fscanf(f, "%lf %lf %lf %lf %lf", &p[0], &p[1], &p[2], &r, &e) == 5 && fabs(p[0]) < 2000 && fabs(p[1]) < 2000 &&
	    fabs(p[2]) < 2000) {
		memcpy(c->centre, p, sizeof(p));
		c->radius = r;
		c->error = e;
		c->known = true;
	}
	fclose(f);
}

/*
 * The field without most of the magnetometer's noise (about 0.4 uT: three degrees of heading where the field is steep). P
 * goes a small part of the way from the last one given, the whole way when it is COMPASS_MOVED or more off: that is the
 * phone turning, which is not to lag.
 */
#define COMPASS_MOVED           3.0     /* uT */
#define COMPASS_STEADY          0.05    /* the least part */

static void
compass_steady(double last[4], double p[3], uint64_t now_us)
{
	double x = p[0] - last[0], y = p[1] - last[1], z = p[2] - last[2];
	double part = (x * x + y * y + z * z) / (COMPASS_MOVED * COMPASS_MOVED);

	part = now_us / 1e6 - last[3] > 0.5 || part > 1 ? 1 : COMPASS_STEADY + (1 - COMPASS_STEADY) * part;
	last[3] = now_us / 1e6;
	for (unsigned axis = 0; axis < 3; axis++) {
		last[axis] += part * (p[axis] - last[axis]);
		p[axis] = last[axis];
	}
}

static void *
compass_thread(void *client)
{
	static mach_timebase_info_data_t base;
	motion_event_fn create = (motion_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateCompassEvent");
	struct motion_feed feed = { 0 };
	struct service *kept = NULL;
	IOHIDServiceClientRef service;
	static struct compass_calibration calibration;
	double steady[4] = { 0 };
	uint64_t saved_us = 0;
	long long said = -2;
	unsigned sent = 0;

	pthread_setname_np("hakios compass");
	compass_file(&calibration, false);
	mach_timebase_info(&base);
	for (int waited = 0; orientation_kernel_number("hw.sensors.magnetic") != 1; sleep(1)) {
		if (++waited > ORIENTATION_WAIT_S) {
			return NULL;            /* (a hub without a magnetometer) */
		}
	}
	if (create == NULL) {
		say("hakios: compass: this Darwin's IOKit has no IOHIDEventCreateCompassEvent: no compass service\n");
		return NULL;
	}
	service = make_service_kept((IOHIDEventSystemClientRef)client, "HakiOS compass", HID_PAGE_APPLE_VENDOR, HID_USAGE_COMPASS,
	    false, &kept);
	say("hakios: compass: service %p\n", (void *)service);
	while (service != NULL) {
		long long asked = kept->report_interval;
		char text[96];
		size_t size = sizeof(text) - 1;
		unsigned number;
		unsigned long long time;
		int nt[3];

		if (asked != said) {
			say("hakios: compass: asked for a sample every %lld us\n", asked);
			said = asked;
		}
		if (asked <= 0) {
			usleep(HUB_IDLE_MS * 1000);
			continue;
		}
		if (sysctlbyname("hw.sensors.compass", text, &size, NULL, 0) == 0) {
			text[size < sizeof(text) ? size : sizeof(text) - 1] = '\0';
			if (sscanf(text, "%u %llu %d %d %d", &number, &time, &nt[0], &nt[1], &nt[2]) == 5 &&
			    motion_feed_take(&feed, number, time * base.numer / base.denom / 1000, asked)) {
				double p[3] = { nt[0] / 1000.0, nt[1] / 1000.0, nt[2] / 1000.0 };
				uint64_t now_us = time * base.numer / base.denom / 1000;
				IOHIDEventRef event;

				if (compass_learn(&calibration, p) && (saved_us == 0 || now_us - saved_us > 10000000)) {
					saved_us = now_us;
					compass_file(&calibration, true);
				}
				for (unsigned axis = 0; axis < 3; axis++) {
					p[axis] -= calibration.centre[axis];
				}
				compass_steady(steady, p, now_us);
				event = create(NULL, time, p[0], p[1], p[2], 0);

				if (event != NULL) {
					IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
					IOHIDVirtualServiceClientDispatchEvent(service, event);
					CFRelease(event);
					if (sent++ == 0) {
						say("hakios: compass: the first sample sent: %d %d %d nT\n", nt[0], nt[1], nt[2]);
					}
				}
			}
		}
		usleep(COMPASS_LOOK_MS * 1000);
	}
	return NULL;
}

static void *
proximity_thread(void *client)
{
	proximity_event_fn create = (proximity_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateProximtyEvent");       /* (sic) */
	struct service *kept = NULL;
	IOHIDServiceClientRef service;
	int seen_modes = 0, last = -1;
	unsigned changes = 0;

	pthread_setname_np("hakios proximity");
	for (int waited = 0; orientation_kernel_number("hw.sensors.proximity") < 0 || !orientation_opened || !accelerometer_opened; sleep(1)) {
		if (++waited > ORIENTATION_WAIT_S) {
			say("hakios: proximity: no proximity service (the sensor says %ld, the orientation's service %s, the accelerometer's %s)\n",
			    (long)orientation_kernel_number("hw.sensors.proximity"), orientation_opened ? "is there" : "is not",
			    accelerometer_opened ? "is there" : "is not");
			return NULL;
		}
	}
	if (create == NULL) {
		say("hakios: proximity: this Darwin's IOKit has no IOHIDEventCreateProximtyEvent: no proximity service\n");
		return NULL;
	}
	service = make_service_kept((IOHIDEventSystemClientRef)client, "HakiOS proximity sensor", HID_PAGE_APPLE_VENDOR,
	    HID_USAGE_PROXIMITY, false, &kept);
	say("hakios: proximity: service %p\n", (void *)service);
	while (service != NULL) {
		int modes = kept->modes, mode = kept->detection_mode, near;

		if (modes != seen_modes) {
			seen_modes = modes;
			last = -1;              /* (whoever switched it wants the state at once) */
			if (changes++ < 60) {
				say("hakios: proximity: detection mode %d\n", mode);
			}
		}
		if (mode <= 0) {
			usleep(HUB_IDLE_MS * 1000);
			continue;
		}
		near = (int)orientation_kernel_number("hw.sensors.proximity") == 1;
		if (near != last) {
			IOHIDEventRef event = create(NULL, mach_absolute_time(), near ? PROXIMITY_NEAR : 0, 0);

			if (event != NULL) {
				IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
				IOHIDVirtualServiceClientDispatchEvent(service, event);
				keep_last(kept, event);
			}
			if (changes++ < 60) {
				say("hakios: proximity: %s\n", near ? "near" : "far");
			}
			last = near;
		}
		usleep(HUB_PROXIMITY_MS * 1000);
	}
	return NULL;
}

/* From the input thread, after the others: a thread each, if this kernel has a hub's sensors to say. */
static void
hub_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (orientation_kernel_number("hw.sensors.magnetic") < 0) {
		return;
	}
	if (pthread_create(&thread, NULL, compass_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, proximity_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
}

#endif /* HAKIOS_HID_HUB_H */
