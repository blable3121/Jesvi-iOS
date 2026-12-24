/*
 * The sensors' samples (include/board/motion.h), one store for whatever hub the phone has them behind: the audio DSP's
 * of a Snapdragon (board/ssc.c), the satellite receiver's of an Exynos Galaxy (board/bcm4775.c). The hub's driver puts
 * each sample in; Darwin's side reads them (sysctl kern.hakios.motion, kern.hakios.motion_ring) and says which it wants
 * (kern.hakios.sensors_wanted), which the driver follows.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/motion.h>

static LCK_GRP_DECLARE(motion_lock_group, "hakios-motion");
static LCK_MTX_DECLARE(motion_lock, &motion_lock_group);
static struct hakios_motion latest = { .version = HAKIOS_MOTION_VERSION };
static struct hakios_motion_ring ring = { .version = HAKIOS_MOTION_VERSION };

/* the orientation, the brightness, the steps and the pick-up gesture from the start */
static uint32_t wanted = 1u << HAKIOS_MOTION_ACCEL | 1u << HAKIOS_MOTION_LIGHT | 1u << HAKIOS_MOTION_STEPS | 1u << HAKIOS_MOTION_PICKUP;

/*
 * A phone turned from the computer, for a test nobody has to hold it for: with the first word of a sensor's row not 0,
 * its samples are the row's other three (float bits) in place of the chip's. Written through the loader only
 * (fastboot oem registers); nothing in the system sets it.
 */
volatile uint32_t hakios_motion_pretend[HAKIOS_MOTION_SENSORS][4] = { { 0 } };

uint32_t
hakios_motion_keep(unsigned sensor, uint64_t hub_time, const uint32_t chip[3], int32_t accuracy)
{
	const volatile uint32_t *p = hakios_motion_pretend[sensor];
	uint32_t v[3] = { p[0] ? p[1] : chip[0], p[0] ? p[2] : chip[1], p[0] ? p[3] : chip[2] };
	struct hakios_motion_sample *s = &latest.sample[sensor];
	uint32_t count, at;

	lck_mtx_lock(&motion_lock);
	count = ++s->count;
	at = (count - 1) % HAKIOS_MOTION_RING;
	s->time = mach_absolute_time();
	s->hub_time = hub_time;
	memcpy(s->v, v, sizeof(v));
	s->accuracy = accuracy;
	ring.count[sensor] = count;
	ring.sample[sensor][at].time = s->time;
	memcpy(ring.sample[sensor][at].v, v, sizeof(s->v));
	ring.sample[sensor][at].accuracy = accuracy;
	lck_mtx_unlock(&motion_lock);
	return count;
}

void
hakios_motion_has(unsigned sensor)
{
	lck_mtx_lock(&motion_lock);
	latest.found |= 1u << sensor;
	lck_mtx_unlock(&motion_lock);
}

void
hakios_motion_streams(uint32_t sensors, bool on, uint32_t rate)
{
	lck_mtx_lock(&motion_lock);
	latest.streaming = on ? latest.streaming | sensors : latest.streaming & ~sensors;
	for (unsigned s = 0; s < HAKIOS_MOTION_SENSORS && on; s++) {
		if (sensors >> s & 1) {
			latest.rate[s] = rate;
		}
	}
	lck_mtx_unlock(&motion_lock);
}

void
hakios_motion_latest(struct hakios_motion *m)
{
	lck_mtx_lock(&motion_lock);
	*m = latest;
	lck_mtx_unlock(&motion_lock);
}

/*
 * A program that reads the sensors itself (kern.hakios.motion_live, motion_turn: components/sensors) wants them while it
 * reads: each reading keeps its sensors on for LEASE_MS more. Nothing is to be taken back when it stops or dies.
 */
#define LEASE_MS                1500
static uint64_t lease_end[HAKIOS_MOTION_SENSORS];
static void (*changed)(void);

static uint32_t
leased(void)
{
	const uint64_t now = mach_absolute_time();
	uint32_t bits = 0;

	for (unsigned s = 0; s < HAKIOS_MOTION_SENSORS; s++) {
		if (__atomic_load_n(&lease_end[s], __ATOMIC_RELAXED) > now) {
			bits |= 1u << s;
		}
	}
	return bits;
}

static void
lease(uint32_t sensors)
{
	const uint32_t before = leased();
	void (*tell)(void) = __atomic_load_n(&changed, __ATOMIC_ACQUIRE);
	uint64_t length;

	nanoseconds_to_absolutetime(LEASE_MS * 1000000ull, &length);
	for (unsigned s = 0; s < HAKIOS_MOTION_SENSORS; s++) {
		if (sensors >> s & 1) {
			__atomic_store_n(&lease_end[s], mach_absolute_time() + length, __ATOMIC_RELAXED);
		}
	}
	if ((sensors & ~before) != 0 && tell != NULL) {
		tell();
	}
}

uint32_t
hakios_motion_wanted(void)
{
	const uint32_t read = leased();

	return __atomic_load_n(&wanted, __ATOMIC_RELAXED) | read | HAKIOS_MOTION_FAST(read);
}

void
hakios_motion_tell(void (*function)(void))
{
	__atomic_store_n(&changed, function, __ATOMIC_RELEASE);
}

static int
sysctl_motion SYSCTL_HANDLER_ARGS
{
	struct hakios_motion m;

#pragma unused(oidp, arg1)
	if (arg2 != 0 && req->oldptr != USER_ADDR_NULL) {
		lease((uint32_t)arg2);
	}
	hakios_motion_latest(&m);
	return SYSCTL_OUT(req, &m, sizeof(m));
}

/* set by the sensors' users (backboardd's services: userland/userland/src/hid_sensors.h) */
static int
sysctl_sensors_wanted SYSCTL_HANDLER_ARGS
{
	int value = (int)__atomic_load_n(&wanted, __ATOMIC_RELAXED), error;
	void (*tell)(void);

#pragma unused(oidp, arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if ((value & ~(HAKIOS_MOTION_ALL | HAKIOS_MOTION_FAST(HAKIOS_MOTION_ALL))) != 0) {
		return EINVAL;
	}
	__atomic_store_n(&wanted, (uint32_t)value, __ATOMIC_RELAXED);
	tell = __atomic_load_n(&changed, __ATOMIC_ACQUIRE);
	if (tell != NULL) {
		tell();
	}
	return 0;
}

static int
sysctl_motion_ring SYSCTL_HANDLER_ARGS
{
	struct hakios_motion_ring *r = kalloc_data(sizeof(*r), Z_WAITOK);
	int error;

#pragma unused(oidp, arg1, arg2)
	if (r == NULL) {
		return ENOMEM;
	}
	lck_mtx_lock(&motion_lock);
	*r = ring;
	lck_mtx_unlock(&motion_lock);
	error = SYSCTL_OUT(req, r, sizeof(*r));
	kfree_data(r, sizeof(*r));
	return error;
}

static int field_calibrated;            /* the magnetometer's samples are the Earth's field: the hub takes the phone's own off */

void
hakios_motion_field_calibrated(void)
{
	field_calibrated = 1;
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, field_calibrated, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, &field_calibrated, 0,
    "the magnetometer's samples come calibrated from its hub (components/location reads it)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, motion_ring, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_motion_ring, "S,hakios_motion_ring", "every sensor's last samples (struct hakios_motion_ring, sys/board/motion.h)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sensors_wanted, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_sensors_wanted, "I", "the sensors that are to stream, a bit each (sys/board/motion.h)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, motion, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_motion, "S,hakios_motion", "the motion sensors' latest samples (struct hakios_motion, sys/board/motion.h)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, motion_live, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL,
    1 << HAKIOS_MOTION_ACCEL | 1 << HAKIOS_MOTION_GYRO | 1 << HAKIOS_MOTION_MAG, sysctl_motion, "S,hakios_motion",
    "the same, the accelerometer, the gyroscope and the magnetometer kept on by the reading");
SYSCTL_PROC(_kern_hakios, OID_AUTO, motion_turn, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL,
    1 << HAKIOS_MOTION_GYRO, sysctl_motion, "S,hakios_motion", "the same, the gyroscope kept on by the reading");
