/*
 * libhakios-motion.dylib: motion and heading for an application (etc/inject.conf names them: the Compass), from ios-hyper's
 * components/sensors/motion.m (melvincarroz, itself on HakiOS), changed: the samples are this kernel's (sysctl
 * kern.hakios.motion_live, struct hakios_motion), the field comes calibrated from the sensor hub, and there is no barometer
 * here, so that CMAltimeter stays Apple's.
 *
 * An iPhone's applications take attitude and heading from its sensor processor's HID service. There is none here, and what
 * CoreMotion mixed by itself in its place kept the Compass at its first reading. So, inside the application:
 *   - CMMotionManager answers by itself: accelerometer, gyroscope, magnetometer, and device motion (the attitude by
 *     Madgwick's filter, gravity, the user's acceleration, the field, the heading), asked for or pushed;
 *   - CLLocationManager's heading: the magnetic one of the device's top. The true one is not known: -1.
 * The reading keeps the sensors on (board/motion.c), so nothing is to be turned off when the application goes.
 * With no accelerometer nothing is changed. Boot-arg motion_own=0: likewise.
 */
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "../../include/board/motion.h"

static int console = -1;

static void say(const char *fmt, ...)
{
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios: motion in %s: ", getprogname());
	va_list ap;
	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	if (console < 0) console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (console >= 0) (void)write(console, line, (size_t)n);
}

/* ------------------------------------------------------------------ the kernel's values + the fusion */

typedef struct {
	double t;               /* seconds since boot (CMLogItem's clock: mach_absolute_time) */
	double a[3];            /* g, Apple's sign: flat face up = (0, 0, -1) */
	double w[3];            /* rad/s */
	bool has_w;
	double m[3];            /* uT */
	int m_status;           /* -1 none, 0 unreliable .. 3 high */
	double q[4];            /* w x y z: device attitude */
	double heading;         /* degrees from magnetic north of the device's top, -1 unknown */
} state_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static state_t now_state = { .m_status = -1, .q = { 1, 0, 0, 0 }, .heading = -1 };
static double ticks_to_s;
static unsigned users;                  /* consumers that want the sampler running */
static pthread_t sampler_thread;
static bool sampler_started;
static double sample_interval = 0.01;   /* the fastest any consumer asked for (s) */
static uint32_t last_number;
static double fusion_t;

static void madgwick(double q[4], const double g_up[3], const double w[3], const double *m, double dt)
{
	double q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
	double gx = w[0], gy = w[1], gz = w[2];
	double ax = g_up[0], ay = g_up[1], az = g_up[2];
	const double beta = 0.08;
	double qd0 = 0.5 * (-q1 * gx - q2 * gy - q3 * gz);
	double qd1 = 0.5 * (q0 * gx + q2 * gz - q3 * gy);
	double qd2 = 0.5 * (q0 * gy - q1 * gz + q3 * gx);
	double qd3 = 0.5 * (q0 * gz + q1 * gy - q2 * gx);
	double an = sqrt(ax * ax + ay * ay + az * az);
	if (an > 1e-6) {
		ax /= an; ay /= an; az /= an;
		double s0, s1, s2, s3;
		if (m != NULL) {
			double mx = m[0], my = m[1], mz = m[2];
			double mn = sqrt(mx * mx + my * my + mz * mz);
			if (mn < 1e-6) goto imu_only;
			mx /= mn; my /= mn; mz /= mn;
			double hx = 2 * mx * (0.5 - q2 * q2 - q3 * q3) + 2 * my * (q1 * q2 - q0 * q3) + 2 * mz * (q1 * q3 + q0 * q2);
			double hy = 2 * mx * (q1 * q2 + q0 * q3) + 2 * my * (0.5 - q1 * q1 - q3 * q3) + 2 * mz * (q2 * q3 - q0 * q1);
			double bx = sqrt(hx * hx + hy * hy);
			double bz = 2 * mx * (q1 * q3 - q0 * q2) + 2 * my * (q2 * q3 + q0 * q1) + 2 * mz * (0.5 - q1 * q1 - q2 * q2);
			double f1 = 2 * (q1 * q3 - q0 * q2) - ax, f2 = 2 * (q0 * q1 + q2 * q3) - ay, f3 = 2 * (0.5 - q1 * q1 - q2 * q2) - az;
			double f4 = 2 * bx * (0.5 - q2 * q2 - q3 * q3) + 2 * bz * (q1 * q3 - q0 * q2) - mx;
			double f5 = 2 * bx * (q1 * q2 - q0 * q3) + 2 * bz * (q0 * q1 + q2 * q3) - my;
			double f6 = 2 * bx * (q0 * q2 + q1 * q3) + 2 * bz * (0.5 - q1 * q1 - q2 * q2) - mz;
			s0 = -2 * q2 * f1 + 2 * q1 * f2 - 2 * bz * q2 * f4 + (-2 * bx * q3 + 2 * bz * q1) * f5 + 2 * bx * q2 * f6;
			s1 = 2 * q3 * f1 + 2 * q0 * f2 - 4 * q1 * f3 + 2 * bz * q3 * f4 + (2 * bx * q2 + 2 * bz * q0) * f5 +
			    (2 * bx * q3 - 4 * bz * q1) * f6;
			s2 = -2 * q0 * f1 + 2 * q3 * f2 - 4 * q2 * f3 + (-4 * bx * q2 - 2 * bz * q0) * f4 + (2 * bx * q1 + 2 * bz * q3) * f5 +
			    (2 * bx * q0 - 4 * bz * q2) * f6;
			s3 = 2 * q1 * f1 + 2 * q2 * f2 + (-4 * bx * q3 + 2 * bz * q1) * f4 + (-2 * bx * q0 + 2 * bz * q2) * f5 + 2 * bx * q1 * f6;
		} else {
imu_only:
			s0 = 4 * q0 * q2 * q2 + 2 * q2 * ax + 4 * q0 * q1 * q1 - 2 * q1 * ay;
			s1 = 4 * q1 * q3 * q3 - 2 * q3 * ax + 4 * q0 * q0 * q1 - 2 * q0 * ay - 4 * q1 + 8 * q1 * q1 * q1 + 8 * q1 * q2 * q2 + 4 * q1 * az;
			s2 = 4 * q0 * q0 * q2 + 2 * q0 * ax + 4 * q2 * q3 * q3 - 2 * q3 * ay - 4 * q2 + 8 * q2 * q1 * q1 + 8 * q2 * q2 * q2 + 4 * q2 * az;
			s3 = 4 * q1 * q1 * q3 - 2 * q1 * ax + 4 * q2 * q2 * q3 - 2 * q2 * ay;
		}
		double sn = sqrt(s0 * s0 + s1 * s1 + s2 * s2 + s3 * s3);
		if (sn > 1e-9) {
			qd0 -= beta * s0 / sn; qd1 -= beta * s1 / sn; qd2 -= beta * s2 / sn; qd3 -= beta * s3 / sn;
		}
	}
	q0 += qd0 * dt; q1 += qd1 * dt; q2 += qd2 * dt; q3 += qd3 * dt;
	double n = sqrt(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
	q[0] = q0 / n; q[1] = q1 / n; q[2] = q2 / n; q[3] = q3 / n;
}

/* tilt-compensated heading of the device's top (+Y), degrees 0..360 from magnetic north (Android's getRotationMatrix) */
static double heading_of(const double a[3], const double m[3])
{
	double up[3] = { -a[0], -a[1], -a[2] };
	double e[3] = { m[1] * up[2] - m[2] * up[1], m[2] * up[0] - m[0] * up[2], m[0] * up[1] - m[1] * up[0] };
	double en = sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), un = sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
	if (en < 1e-6 || un < 1e-6) return -1;
	for (int i = 0; i < 3; i++) { e[i] /= en; up[i] /= un; }
	double n[3] = { up[1] * e[2] - up[2] * e[1], up[2] * e[0] - up[0] * e[2], up[0] * e[1] - up[1] * e[0] };
	double h = atan2(e[1], n[1]) * 180.0 / M_PI;
	return h < 0 ? h + 360 : h;
}

/*
 * One accelerometer sample and one of the field give a restless heading: a hand's shake tilts the "horizontal" plane, and
 * where the field is steep a degree of tilt is two of heading. So gravity and field are low-passed, the heading follows the
 * gyroscope's turn about the vertical, and is pulled towards the field's (0.8 s; at once when they are far apart). A field
 * that is not the Earth's (a magnet nearby) does not pull; after 10 s without one there is no heading.
 */
static double g_lp[3], m_lp[3], fused_h = -1, said_t;
static bool lp_ok;

static double wrap180(double d)
{
	d = fmod(d + 540.0, 360.0);
	return d - 180.0;
}

static void update_heading(state_t *s, double dt, int ms)
{
	if (!lp_ok) dt = 0;
	double ka = dt > 0 ? dt / (0.20 + dt) : 1, km = dt > 0 ? dt / (0.12 + dt) : 1;
	for (int i = 0; i < 3; i++) {
		g_lp[i] += ka * (s->a[i] - g_lp[i]);
		if (ms >= 0) m_lp[i] += km * (s->m[i] - m_lp[i]);
	}
	lp_ok = true;
	if (ms < 0) { fused_h = -1; s->heading = -1; return; }
	double raw = heading_of(g_lp, m_lp);
	double mn = sqrt(m_lp[0] * m_lp[0] + m_lp[1] * m_lp[1] + m_lp[2] * m_lp[2]);
	double gn = sqrt(g_lp[0] * g_lp[0] + g_lp[1] * g_lp[1] + g_lp[2] * g_lp[2]);
	bool trust = raw >= 0 && mn > 15 && mn < 90;
	if (fused_h < 0) {
		if (trust) fused_h = raw;
	} else {
		if (s->has_w && dt > 0 && gn > 1e-3) {
			/* the turn about "up" (= -gravity), right-handed: counter-clockwise seen from above lowers the heading */
			double up_rate = -(s->w[0] * g_lp[0] + s->w[1] * g_lp[1] + s->w[2] * g_lp[2]) / gn;
			fused_h -= up_rate * dt * 180.0 / M_PI;
		}
		if (trust && dt > 0) {
			double e = wrap180(raw - fused_h);
			double tau = fabs(e) > 45 ? 0.15 : s->has_w ? 0.8 : 0.25;
			fused_h += e * dt / (tau + dt);
		}
		fused_h = fmod(fused_h + 720.0, 360.0);
	}
	static double trust_t;
	if (trust) trust_t = s->t;
	s->heading = fused_h >= 0 && s->t - trust_t <= 10 ? fused_h : -1;
	if (s->t - said_t >= 10 && mn > 0 && gn > 0) {
		said_t = s->t;
		double dip = asin(fmax(-1, fmin(1, (m_lp[0] * g_lp[0] + m_lp[1] * g_lp[1] + m_lp[2] * g_lp[2]) / (mn * gn)))) * 180 / M_PI;
		say("compass: heading %.0f (magnetic %.0f) field %.1f uT dip %.0f status %d%s", fused_h, raw, mn, dip, ms,
		    s->has_w ? "" : " (no gyroscope)");
	}
}

static bool
latest(struct hakios_motion *m)
{
	size_t size = sizeof(*m);

	return sysctlbyname("kern.hakios.motion_live", m, &size, NULL, 0) == 0 && size == sizeof(*m) && m->version == HAKIOS_MOTION_VERSION;
}

static void
values(double to[3], const struct hakios_motion_sample *sample, double scale)
{
	float f[3];

	memcpy(f, sample->v, sizeof(f));
	for (int i = 0; i < 3; i++) to[i] = (double)f[i] * scale;
}

#define G 9.80665

static void sample_once(void)
{
	struct hakios_motion got;
	const struct hakios_motion_sample *acc = &got.sample[HAKIOS_MOTION_ACCEL], *gyro = &got.sample[HAKIOS_MOTION_GYRO],
	    *mag = &got.sample[HAKIOS_MOTION_MAG];

	if (!latest(&got) || acc->count == 0) return;
	pthread_mutex_lock(&lock);
	state_t *s = &now_state;
	/* Android's sign of the acceleration is the opposite of Apple's; the other two are alike */
	values(s->a, acc, -1 / G);
	s->has_w = gyro->count != 0 && (got.streaming >> HAKIOS_MOTION_GYRO & 1);
	if (s->has_w) values(s->w, gyro, 1);
	const int ms = mag->count != 0 ? mag->accuracy : -1;
	if (ms >= 0) values(s->m, mag, 1);
	s->m_status = ms;
	/* (a step for each new sample of the gyroscope: of the accelerometer without one) */
	const struct hakios_motion_sample *step = s->has_w ? gyro : acc;
	const double t = (double)step->time * ticks_to_s;
	if (step->count != last_number) {
		const double dt = fusion_t > 0 ? t - fusion_t : 0;
		if (dt > 0 && dt < 0.5) {
			double up[3] = { -s->a[0], -s->a[1], -s->a[2] }, zero[3] = { 0, 0, 0 };
			madgwick(s->q, up, s->has_w ? s->w : zero, ms >= 1 ? s->m : NULL, dt);
		} else {
			lp_ok = false;          /* (after a pause the heading starts from the field again) */
			fused_h = -1;
		}
		fusion_t = t;
		last_number = step->count;
		s->t = t;
		update_heading(s, dt > 0 && dt < 0.5 ? dt : 0, ms);
	}
	if (ms < 0) s->heading = -1;
	pthread_mutex_unlock(&lock);
}

static void *sampler(void *arg)
{
	(void)arg;
	pthread_setname_np("hakios-motion");
	for (;;) {
		bool run;
		double every;
		pthread_mutex_lock(&lock);
		run = users > 0;
		every = sample_interval;
		pthread_mutex_unlock(&lock);
		if (run) sample_once();
		usleep(run ? (useconds_t)(fmax(every, 0.005) * 1e6) : 200000);
	}
	return NULL;
}

static void want(double interval)
{
	pthread_mutex_lock(&lock);
	users++;
	if (interval > 0 && interval < sample_interval) sample_interval = interval;
	if (!sampler_started) {
		sampler_started = true;
		pthread_create(&sampler_thread, NULL, sampler, NULL);
	}
	pthread_mutex_unlock(&lock);
	sample_once();
}

static void unwant(void)
{
	pthread_mutex_lock(&lock);
	if (users > 0 && --users == 0) sample_interval = 0.01;
	pthread_mutex_unlock(&lock);
}

static state_t snapshot(void)
{
	pthread_mutex_lock(&lock);
	state_t s = now_state;
	pthread_mutex_unlock(&lock);
	return s;
}

/* ------------------------------------------------------------------ CoreMotion's data objects, answered here */

@interface HKAccelData : CMAccelerometerData { @public CMAcceleration acc; NSTimeInterval ts; } @end
@implementation HKAccelData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMAcceleration)acceleration { return acc; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKGyroData : CMGyroData { @public CMRotationRate rate; NSTimeInterval ts; } @end
@implementation HKGyroData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMRotationRate)rotationRate { return rate; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKMagData : CMMagnetometerData { @public CMMagneticField field; NSTimeInterval ts; } @end
@implementation HKMagData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMMagneticField)magneticField { return field; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKAttitude : CMAttitude { @public double q[4]; } @end
@implementation HKAttitude
- (CMQuaternion)quaternion { CMQuaternion r = { q[1], q[2], q[3], q[0] }; return r; }
- (double)roll { return atan2(2 * (q[0] * q[2] - q[3] * q[1]), 1 - 2 * (q[1] * q[1] + q[2] * q[2])); }
- (double)pitch { double v = 2 * (q[0] * q[1] + q[2] * q[3]); return asin(fmax(-1, fmin(1, v))); }
- (double)yaw { return atan2(2 * (q[0] * q[3] + q[1] * q[2]), 1 - 2 * (q[1] * q[1] + q[3] * q[3])); }
- (CMRotationMatrix)rotationMatrix
{
	double w = q[0], x = q[1], y = q[2], z = q[3];
	CMRotationMatrix m = {
		1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y),
		2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x),
		2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y),
	};
	return m;
}
- (void)multiplyByInverseOfAttitude:(CMAttitude *)other
{
	CMQuaternion o = other.quaternion;      /* this = inverse(other) * this */
	double ow = o.w, ox = -o.x, oy = -o.y, oz = -o.z;
	double w = q[0], x = q[1], y = q[2], z = q[3];
	q[0] = ow * w - ox * x - oy * y - oz * z;
	q[1] = ow * x + ox * w + oy * z - oz * y;
	q[2] = ow * y - ox * z + oy * w + oz * x;
	q[3] = ow * z + ox * y - oy * x + oz * w;
}
- (id)copyWithZone:(NSZone *)zone
{
	HKAttitude *c = [HKAttitude allocWithZone:zone];
	memcpy(c->q, q, sizeof(q));
	return c;
}
@end

@interface HKDeviceMotion : CMDeviceMotion
{
@public
	HKAttitude *att; CMRotationRate rate; CMAcceleration grav, user; CMCalibratedMagneticField cal; double head; NSTimeInterval ts;
}
@end
@implementation HKDeviceMotion
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMAttitude *)attitude { return att; }
- (CMRotationRate)rotationRate { return rate; }
- (CMAcceleration)gravity { return grav; }
- (CMAcceleration)userAcceleration { return user; }
- (CMCalibratedMagneticField)magneticField { return cal; }
- (double)heading { return head; }
/* Compass reads it on every update (CoreMotion's CLMotionTypeCompassCalibrationLevel, the same numbers as
 * CMMagneticFieldCalibrationAccuracy: -1 uncalibrated .. 2 high); the stub's 0 = "low" */
- (int)magneticFieldCalibrationLevel { return (int)cal.accuracy; }
- (CMDeviceMotionSensorLocation)sensorLocation { return CMDeviceMotionSensorLocationDefault; }
- (NSTimeInterval)timestamp { return ts; }
@end

static HKAccelData *accel_data(const state_t *s)
{
	HKAccelData *d = [HKAccelData alloc];
	d->acc = (CMAcceleration){ s->a[0], s->a[1], s->a[2] };
	d->ts = s->t;
	return d;
}

static HKGyroData *gyro_data(const state_t *s)
{
	HKGyroData *d = [HKGyroData alloc];
	d->rate = s->has_w ? (CMRotationRate){ s->w[0], s->w[1], s->w[2] } : (CMRotationRate){ 0, 0, 0 };
	d->ts = s->t;
	return d;
}

static HKMagData *mag_data(const state_t *s)
{
	HKMagData *d = [HKMagData alloc];
	d->field = (CMMagneticField){ s->m[0], s->m[1], s->m[2] };
	d->ts = s->t;
	return d;
}

static HKDeviceMotion *motion_data(const state_t *s)
{
	HKDeviceMotion *d = [HKDeviceMotion alloc];
	d->att = [HKAttitude alloc];
	memcpy(d->att->q, s->q, sizeof(s->q));
	d->rate = s->has_w ? (CMRotationRate){ s->w[0], s->w[1], s->w[2] } : (CMRotationRate){ 0, 0, 0 };
	/* gravity in the device's frame from the attitude: the world's down (0, 0, -1), Apple's sign */
	double w = s->q[0], x = s->q[1], y = s->q[2], z = s->q[3];
	double gxv = 2 * (x * z - w * y), gyv = 2 * (w * x + y * z), gzv = w * w - x * x - y * y + z * z;
	d->grav = (CMAcceleration){ -gxv, -gyv, -gzv };
	d->user = (CMAcceleration){ s->a[0] - d->grav.x, s->a[1] - d->grav.y, s->a[2] - d->grav.z };
	CMMagneticFieldCalibrationAccuracy acc = s->m_status >= 3 ? CMMagneticFieldCalibrationAccuracyHigh :
	    s->m_status == 2 ? CMMagneticFieldCalibrationAccuracyMedium : s->m_status == 1 ? CMMagneticFieldCalibrationAccuracyLow :
	    CMMagneticFieldCalibrationAccuracyUncalibrated;
	d->cal = (CMCalibratedMagneticField){ { s->m[0], s->m[1], s->m[2] }, acc };
	d->head = s->heading;
	d->ts = s->t;
	return d;
}

/* ------------------------------------------------------------------ CMMotionManager */

enum { K_ACC, K_GYRO, K_MAG, K_DM, K_N };

static const void *mm_key = &mm_key;

@interface HKMMBox : NSObject
{
@public
	double interval[K_N];
	bool active[K_N];
	dispatch_source_t timer[K_N];
	CMAttitudeReferenceFrame frame;
	bool shows_display;
}
@end
@implementation HKMMBox
- (void)dealloc
{
	for (int k = 0; k < K_N; k++) {
		if (timer[k]) { dispatch_source_cancel(timer[k]); timer[k] = nil; }
		if (active[k]) unwant();
	}
}
@end

static HKMMBox *mm_of(id self)
{
	HKMMBox *box = objc_getAssociatedObject(self, mm_key);
	if (box == nil) {
		box = [[HKMMBox alloc] init];
		for (int k = 0; k < K_N; k++) box->interval[k] = 0.01;
		box->frame = CMAttitudeReferenceFrameXArbitraryZVertical;
		objc_setAssociatedObject(self, mm_key, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return box;
}

static id data_of(int k)
{
	state_t s = snapshot();
	switch (k) {
	case K_ACC: return accel_data(&s);
	case K_GYRO: return gyro_data(&s);
	case K_MAG: return mag_data(&s);
	default: return motion_data(&s);
	}
}

static void mm_start(id self, int k, NSOperationQueue *queue, id handler)
{
	HKMMBox *mm = mm_of(self);
	if (!mm->active[k]) want(mm->interval[k]);
	mm->active[k] = true;
	if (mm->timer[k]) { dispatch_source_cancel(mm->timer[k]); mm->timer[k] = nil; }
	if (queue == nil || handler == nil) return;     /* pull form: the property answers */
	dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
	uint64_t ns = (uint64_t)(fmax(mm->interval[k], 0.005) * 1e9);
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, ns / 10);
	id h = [handler copy];
	dispatch_source_set_event_handler(t, ^{
		id d = data_of(k);
		[queue addOperationWithBlock:^{ ((void (^)(id, NSError *))h)(d, nil); }];
	});
	mm->timer[k] = t;
	dispatch_resume(t);
}

static void mm_stop(id self, int k)
{
	HKMMBox *mm = mm_of(self);
	if (mm->timer[k]) { dispatch_source_cancel(mm->timer[k]); mm->timer[k] = nil; }
	if (mm->active[k]) unwant();
	mm->active[k] = false;
}

/* every (class, selector) given our own code: the rest of such a class is stubbed (stub_rest) */
#define PUT_MAX 160
static struct { Class c; SEL s; } puts_done[PUT_MAX];
static int puts_n;

static void put(Class c, const char *sel, id block, const char *types)
{
	SEL s = sel_registerName(sel);
	IMP imp = imp_implementationWithBlock(block);
	if (puts_n < PUT_MAX) { puts_done[puts_n].c = c; puts_done[puts_n].s = s; puts_n++; }
	Method m = class_getInstanceMethod(c, s);
	if (m) method_setImplementation(m, imp);
	else class_addMethod(c, s, imp, types);
}

static void put_class(Class c, const char *sel, id block, const char *types)
{
	put(object_getClass(c), sel, block, types);
}

/* Apple's -dealloc would tear down the internals its -init made, which ours never made: NSObject's alone (it also
 * releases the associated state) */
static void plain_dealloc(Class c)
{
	SEL s = sel_registerName("dealloc");
	Method m = class_getInstanceMethod(c, s);
	IMP imp = imp_implementationWithBlock(^void(__unsafe_unretained id self) {
		struct objc_super sup = { self, [NSObject class] };
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, s);
	});
	if (m) method_setImplementation(m, imp);
}

/*
 * Our -init never makes Apple's
 * internals (self+8 stays nil), so an Apple method of the class that we did not replace reads nil+0x108: CoreMotion
 * 24A437 0x1a84282b4, a setter ("internal->field != new value"), called straight from Compass. Every instance method of
 * such a class that is not ours answers zero / nil / nothing instead; its first call is named on the console. Methods
 * that return a structure are left as they are (said once at start).
 */
/* a stub for one method of `cls` named `name` of type `types`: zero / nil / nothing; an init* answers [self init] (ours);
 * nil when the return type is a structure (left alone) */
static IMP make_stub(const char *cls, const char *name, const char *types, bool data)
{
	while (*types && strchr("rnNoORV", *types)) types++;
	char kind = *types;
	__block bool told = false;
	void (^tell)(void) = ^{ if (!told) { told = true; say("%s: -%s answered by a stub (Apple's internals not made)", cls, name); } };
	id block;
	if (kind == '@' && strncmp(name, "init", 4) == 0) {
		block = data ? ^id(id self) { tell(); return self; } :
		    ^id(id self) { tell(); return ((id (*)(id, SEL))objc_msgSend)(self, @selector(init)); };
	} else if (kind == 'v') block = ^void(id self) { (void)self; tell(); };
	else if (kind == 'd') block = ^double(id self) { (void)self; tell(); return 0; };
	else if (kind == 'f') block = ^float(id self) { (void)self; tell(); return 0; };
	else if (kind && strchr("BcCsSiIlLqQ@#:*^", kind)) block = ^long(id self) { (void)self; tell(); return 0; };
	else return NULL;
	return imp_implementationWithBlock(block);
}

static bool skipped(const char *name)
{
	return strcmp(name, ".cxx_destruct") == 0 || strcmp(name, "dealloc") == 0 || strcmp(name, "copyWithZone:") == 0 ||
	    strcmp(name, "class") == 0 || strcmp(name, "retain") == 0 || strcmp(name, "release") == 0 ||
	    strcmp(name, "autorelease") == 0;
}

static void stub_rest(Class c)
{
	unsigned n = 0, stubbed = 0;
	Method *list = class_copyMethodList(c, &n);
	for (unsigned i = 0; i < n; i++) {
		SEL s = method_getName(list[i]);
		const char *types = method_getTypeEncoding(list[i]), *name = sel_getName(s);
		bool ours = false;
		for (int j = 0; j < puts_n && !ours; j++) ours = puts_done[j].c == c && puts_done[j].s == s;
		if (ours || types == NULL || skipped(name)) continue;
		IMP stub = make_stub(class_getName(c), name, types, false);
		if (stub == NULL) { say("%s: -%s (returns a structure) left as Apple's", class_getName(c), name); continue; }
		method_setImplementation(list[i], stub);
		stubbed++;
	}
	free(list);
	say("%s: %u of its %u methods stubbed", class_getName(c), stubbed, n);
}

/*
 * Our data objects (HKDeviceMotion, HKAttitude, ...): every instance method of their Apple superclasses up to
 * NSObject that the HK class does not implement itself is added TO THE HK CLASS as a stub -- Apple's classes keep theirs,
 * so the real objects CoreMotion makes elsewhere are not touched.
 */
static void stub_data(Class ours)
{
	unsigned added = 0;
	for (Class sup = class_getSuperclass(ours); sup != Nil && sup != [NSObject class]; sup = class_getSuperclass(sup)) {
		unsigned n = 0;
		Method *list = class_copyMethodList(sup, &n);
		for (unsigned i = 0; i < n; i++) {
			const char *name = sel_getName(method_getName(list[i])), *types = method_getTypeEncoding(list[i]);
			if (types == NULL || skipped(name)) continue;
			IMP stub = make_stub(class_getName(ours), name, types, true);
			if (stub == NULL) continue;
			/* class_addMethod: only where the HK class has no method of its own (it overrides the superclass) */
			if (class_addMethod(ours, method_getName(list[i]), stub, types)) added++;
			else imp_removeBlock(stub);
		}
		free(list);
	}
	say("%s: %u of its Apple methods stubbed", class_getName(ours), added);
}

static void hook_motion_manager(void)
{
	Class c = objc_getClass("CMMotionManager");
	if (c == Nil) return;
	/* -init without Apple's connection to locationd: our state lives in an associated object */
	put(c, "init", ^id(id self) {
		struct objc_super sup = { self, [NSObject class] };
		id r = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
		if (r) mm_of(r);
		return r;
	}, "@@:");
	plain_dealloc(c);
	const char *avail[] = { "isAccelerometerAvailable", "isGyroAvailable", "isMagnetometerAvailable", "isDeviceMotionAvailable" };
	for (int k = 0; k < K_N; k++) {
		put(c, avail[k], ^BOOL(id self) { (void)self; return YES; }, "B@:");
	}
	const char *active[] = { "isAccelerometerActive", "isGyroActive", "isMagnetometerActive", "isDeviceMotionActive" };
	const char *getI[] = { "accelerometerUpdateInterval", "gyroUpdateInterval", "magnetometerUpdateInterval", "deviceMotionUpdateInterval" };
	const char *setI[] = { "setAccelerometerUpdateInterval:", "setGyroUpdateInterval:", "setMagnetometerUpdateInterval:",
		"setDeviceMotionUpdateInterval:" };
	const char *data[] = { "accelerometerData", "gyroData", "magnetometerData", "deviceMotion" };
	const char *start[] = { "startAccelerometerUpdates", "startGyroUpdates", "startMagnetometerUpdates", "startDeviceMotionUpdates" };
	const char *startQ[] = { "startAccelerometerUpdatesToQueue:withHandler:", "startGyroUpdatesToQueue:withHandler:",
		"startMagnetometerUpdatesToQueue:withHandler:", "startDeviceMotionUpdatesToQueue:withHandler:" };
	const char *stop[] = { "stopAccelerometerUpdates", "stopGyroUpdates", "stopMagnetometerUpdates", "stopDeviceMotionUpdates" };
	for (int i = 0; i < K_N; i++) {
		const int k = i;
		put(c, active[k], ^BOOL(id self) { return mm_of(self)->active[k]; }, "B@:");
		put(c, getI[k], ^double(id self) { return mm_of(self)->interval[k]; }, "d@:");
		put(c, setI[k], ^void(id self, double v) {
			mm_of(self)->interval[k] = v > 0 ? v : 0.01;
			if (mm_of(self)->active[k]) {           /* (a faster rate takes effect at once) */
				want(v);
				unwant();
			}
		}, "v@:d");
		put(c, data[k], ^id(id self) { return mm_of(self)->active[k] ? data_of(k) : nil; }, "@@:");
		put(c, start[k], ^void(id self) { mm_start(self, k, nil, nil); }, "v@:");
		put(c, startQ[k], ^void(id self, NSOperationQueue *q, id h) { mm_start(self, k, q, h); }, "v@:@@?");
		put(c, stop[k], ^void(id self) { mm_stop(self, k); }, "v@:");
	}
	put(c, "startDeviceMotionUpdatesUsingReferenceFrame:", ^void(id self, NSUInteger f) {
		mm_of(self)->frame = f;
		mm_start(self, K_DM, nil, nil);
	}, "v@:Q");
	put(c, "startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:", ^void(id self, NSUInteger f, NSOperationQueue *q, id h) {
		mm_of(self)->frame = f;
		mm_start(self, K_DM, q, h);
	}, "v@:Q@@?");
	put(c, "attitudeReferenceFrame", ^NSUInteger(id self) { return mm_of(self)->frame; }, "Q@:");
	put(c, "showsDeviceMovementDisplay", ^BOOL(id self) { return mm_of(self)->shows_display; }, "B@:");
	put(c, "setShowsDeviceMovementDisplay:", ^void(id self, BOOL v) { mm_of(self)->shows_display = v; }, "v@:B");
	put_class(c, "availableAttitudeReferenceFrames", ^NSUInteger(id self) {
		(void)self;
		return CMAttitudeReferenceFrameXArbitraryZVertical | CMAttitudeReferenceFrameXArbitraryCorrectedZVertical |
		    CMAttitudeReferenceFrameXMagneticNorthZVertical | CMAttitudeReferenceFrameXTrueNorthZVertical;
	}, "Q@:");
	stub_rest(c);
}

/* ------------------------------------------------------------------ CLLocationManager heading */

@interface HKHeading : CLHeading { @public double mag, acc; double xyz[3]; NSDate *when; } @end
@implementation HKHeading
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CLLocationDirection)magneticHeading { return mag; }
- (CLLocationDirection)trueHeading { return -1; }
- (CLLocationDirectionAccuracy)headingAccuracy { return acc; }
- (CLHeadingComponentValue)x { return xyz[0]; }
- (CLHeadingComponentValue)y { return xyz[1]; }
- (CLHeadingComponentValue)z { return xyz[2]; }
- (NSDate *)timestamp { return when; }
- (NSString *)description { return [NSString stringWithFormat:@"magneticHeading %.1f accuracy %.0f (hakios)", mag, acc]; }
@end

static const void *head_key = &head_key;

@interface HKHeadBox : NSObject { @public dispatch_source_t timer; HKHeading *last; bool on; } @end
@implementation HKHeadBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant(); }
@end

static HKHeading *heading_now(CLDeviceOrientation o)
{
	state_t s = snapshot();
	if (s.heading < 0 || s.m_status < 0) return nil;
	HKHeading *h = [HKHeading alloc];
	double v = s.heading;
	if (o == CLDeviceOrientationLandscapeLeft) v += 90;
	else if (o == CLDeviceOrientationLandscapeRight) v -= 90;
	else if (o == CLDeviceOrientationPortraitUpsideDown) v += 180;
	h->mag = fmod(v + 720, 360);
	h->acc = s.m_status >= 3 ? 5 : s.m_status == 2 ? 15 : s.m_status == 1 ? 30 : -1;
	memcpy(h->xyz, s.m, sizeof(h->xyz));
	h->when = [NSDate date];
	return h;
}

static void hook_location_manager(void)
{
	Class c = objc_getClass("CLLocationManager");
	if (c == Nil) return;
	put_class(c, "headingAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
	put(c, "startUpdatingHeading", ^void(CLLocationManager *self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		if (b == nil) { b = [[HKHeadBox alloc] init]; objc_setAssociatedObject(self, head_key, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
		if (b->timer) dispatch_source_cancel(b->timer);
		if (!b->on) want(0.02);
		b->on = true;
		__weak CLLocationManager *weak = self;
		HKHeadBox *box = b;
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 50000000ull, 5000000ull);
		dispatch_source_set_event_handler(t, ^{
			CLLocationManager *m = weak;
			if (m == nil) return;
			HKHeading *h = heading_now(m.headingOrientation);
			if (h == nil) return;
			double filter = m.headingFilter;
			if (box->last != nil && filter != kCLHeadingFilterNone) {
				double d = fabs(h->mag - box->last->mag);
				if (d > 180) d = 360 - d;
				if (d < filter) return;
			}
			box->last = h;
			id<CLLocationManagerDelegate> del = m.delegate;
			if ([del respondsToSelector:@selector(locationManager:didUpdateHeading:)]) [del locationManager:m didUpdateHeading:h];
		});
		b->timer = t;
		dispatch_resume(t);
	}, "v@:");
	put(c, "stopUpdatingHeading", ^void(id self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		if (b == nil) return;
		if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
		if (b->on) unwant();
		b->on = false;
	}, "v@:");
	put(c, "heading", ^id(CLLocationManager *self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		return b != nil && b->last != nil ? b->last : heading_now(self.headingOrientation);
	}, "@@:");
}

/* ------------------------------------------------------------------ start */

__attribute__((constructor)) static void motion_start(void)
{
	struct hakios_motion m;
	size_t size = sizeof(m);
	char args[1024] = "";
	size_t length = sizeof(args) - 1;
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	ticks_to_s = (double)tb.numer / tb.denom / 1e9;
	if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) != 0) args[0] = 0;
	if (strstr(args, "motion_own=0") != NULL || sysctlbyname("kern.hakios.motion", &m, &size, NULL, 0) != 0 || size != sizeof(m) ||
	    m.version != HAKIOS_MOTION_VERSION || !(m.found >> HAKIOS_MOTION_ACCEL & 1)) {
		say("Apple's CoreMotion stays");
		return;
	}
	hook_motion_manager();
	hook_location_manager();
	stub_data([HKAccelData class]);
	stub_data([HKGyroData class]);
	stub_data([HKMagData class]);
	stub_data([HKAttitude class]);
	stub_data([HKDeviceMotion class]);
	stub_data([HKHeading class]);
	say("answered from the kernel's samples (sensors %#x)", m.found);
}
