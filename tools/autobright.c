// autobright: automatic display brightness for the Yoga 920 Hackintosh from its real ambient light sensor,
// switched by macOS's own System Settings > Displays > "Automatically adjust brightness".
//
//   autobright on | off      install / remove the login agent (once; afterwards use the System Settings switch)
//   autobright status        is the agent installed and running ("on" / "off")
//   autobright read          diagnostic: lux, curve value, brightness, state of the macOS switch
//   autobright run           the agent itself (launchd starts it)
//
// Why an agent: macOS only learns light levels from an SMC light sensor. Here that is the fake ALS0 device, which always
// says 300 lux, while the real sensor sits in the ITE sensor hub on I2C (HID sensor page, input report 2, illuminance
// x 10^-2 lux). With the switch on, macOS therefore just holds your last level and undoes plain
// DisplayServicesSetBrightness changes within a second. The agent changes the brightness with
// DisplayServicesSetBrightnessSmooth(display, delta), the relative call the brightness keys use, which macOS accepts as
// a user adjustment. With the switch off the agent idles and powers its sensor off.
//
// Behaviour
// - Brightness follows a log-lux curve: dark ~20-30 %, dim room 35-50 %, office 60-80 %, daylight 90-100 %.
// - A level you set yourself (keys, Control Centre) is kept until the light changes by 2x, then the curve takes over,
//   except where that would go the wrong way: set to 0 %, the screen stays at 0 % when the lights go off.
//   Your level is not carried over to other light: in a month of logs that was further off than the bare curve.
// - Brighter light counts after 2 readings, darker light only after 5 (one per second), so a hand or a shadow over the
//   sensor does nothing. Fades go up at 10 %/s and down at 5 %/s, in steps ten times a second.
// - On battery macOS dims the panel itself ("Slightly dim the display on battery"). That isn't you: the agent takes the
//   dimmed level as it is and dims its own levels by the same amount.
// - Between fades it wakes up once a second. The sensor is powered (D0, no asynchronous reports, no interrupts) only
//   while the agent is active and the screen is on. After sleep it is re-armed once the screen is back on; dark wakes
//   are left alone.
// Log: ~/.local/share/autobright/autobright.log (touch ~/.local/share/autobright/debug for a per-second trace).
//
// Build: clang -O2 -framework IOKit -framework CoreFoundation -framework ApplicationServices -lobjc \
//        -o ~/.local/bin/autobright autobright.c
// Test:  tools/tests/autobright-test.c runs the behaviour half of this file against a simulated screen and sensor.
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LABEL "org.yoga920.autobright"

#ifndef AUTOBRIGHT_TEST          // the test brings its own clock, screen, sensor and power source

static double mono(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }   // seconds

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) {   // stderr = ~/.local/share/autobright/autobright.log under launchd
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(stderr, "%s ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

// ---------- display brightness (DisplayServices, the API Control Centre uses) ----------
static int (*ds_get)(CGDirectDisplayID, float *);
static int (*ds_smooth)(CGDirectDisplayID, float);   // relative change (brightness keys)

static CGDirectDisplayID builtin_display(void) {
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    if (CGGetOnlineDisplayList(8, ids, &n) != kCGErrorSuccess) return 0;
    for (uint32_t i = 0; i < n; i++)
        if (CGDisplayIsBuiltin(ids[i])) return ids[i];
    return 0;
}

static int load_ds(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_NOW);
    if (!h) return -1;
    ds_get = (int (*)(CGDirectDisplayID, float *))dlsym(h, "DisplayServicesGetBrightness");
    ds_smooth = (int (*)(CGDirectDisplayID, float))dlsym(h, "DisplayServicesSetBrightnessSmooth");
    return ds_get && ds_smooth ? 0 : -1;
}

static int screen_on(void) {     // no while the lid is shut and in dark wakes, too
    CGDirectDisplayID d = builtin_display();
    return d && !CGDisplayIsAsleep(d);
}

static int get_brightness(double *b) {
    CGDirectDisplayID d = builtin_display();
    float f;
    if (!d || ds_get(d, &f) != 0) return -1;
    *b = f;
    return 0;
}

static int change_brightness(double delta) {   // reads back exactly, within 20 ms (measured)
    CGDirectDisplayID d = builtin_display();
    return d && ds_smooth(d, (float)delta) == 0 ? 0 : -1;
}

// ---------- sensor hub (same access pattern as autorotate.c; ITE selectors are 1-based) ----------
#define RID 2                    // ambient light sensor report ID on this hub
#define REPORTING_NONE 1
#define POWER_D0 2
#define POWER_D4 6
#define STATE_READY 2            // sensor state in the input report; 3 = powered off (the lux value is then an old one)
static IOHIDManagerRef manager;
static IOHIDDeviceRef hub;
static IOHIDElementRef power_el, report_el;

static void close_hub(void) {    // forget everything, so that open_hub() also finds a hub that came back as a new device
    if (hub) { IOHIDDeviceClose(hub, kIOHIDOptionsTypeNone); CFRelease(hub); }
    if (power_el) CFRelease(power_el);
    if (report_el) CFRelease(report_el);
    if (manager) { IOHIDManagerClose(manager, kIOHIDOptionsTypeNone); CFRelease(manager); }
    hub = NULL; power_el = report_el = NULL; manager = NULL;
}

static int open_hub(void) {
    if (hub) return 0;
    manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    int page = 0xFF83, usage = 0x80;
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &usage);
    const void *k[] = {CFSTR(kIOHIDPrimaryUsagePageKey), CFSTR(kIOHIDPrimaryUsageKey)}, *v[] = {p, u};
    CFDictionaryRef m = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOHIDManagerSetDeviceMatching(manager, m);
    CFRelease(m); CFRelease(p); CFRelease(u);
    IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone);
    CFSetRef devs = IOHIDManagerCopyDevices(manager);
    if (devs && CFSetGetCount(devs) == 1) {
        CFSetGetValues(devs, (const void **)&hub);
        CFRetain(hub);
    }
    if (devs) CFRelease(devs);
    if (!hub || IOHIDDeviceOpen(hub, kIOHIDOptionsTypeNone) != kIOReturnSuccess) { close_hub(); return -1; }
    CFArrayRef els = IOHIDDeviceCopyMatchingElements(hub, NULL, kIOHIDOptionsTypeNone);
    for (CFIndex i = 0; els && i < CFArrayGetCount(els); i++) {
        IOHIDElementRef e = (IOHIDElementRef)CFArrayGetValueAtIndex(els, i);
        IOHIDElementRef par = IOHIDElementGetParent(e);
        if (!par || IOHIDElementGetReportID(e) != RID || IOHIDElementGetType(e) != kIOHIDElementTypeFeature ||
            IOHIDElementGetUsagePage(e) != 0x20 || IOHIDElementGetUsage(e) != 0xffffffff) continue;
        if (IOHIDElementGetUsage(par) == 0x319 && !power_el) power_el = (IOHIDElementRef)CFRetain(e);
        if (IOHIDElementGetUsage(par) == 0x316 && !report_el) report_el = (IOHIDElementRef)CFRetain(e);
    }
    if (els) CFRelease(els);
    if (!power_el || !report_el) { close_hub(); return -1; }
    return 0;
}

static CFIndex sensor_state(void) {   // POWER_D0 = on; fetches feature report 2, so its other fields keep their values
    IOHIDValueRef v = NULL;
    if (open_hub() != 0 || IOHIDDeviceGetValue(hub, power_el, &v) != kIOReturnSuccess || !v) return -1;
    return IOHIDValueGetIntegerValue(v);
}

static int set_el(IOHIDElementRef e, CFIndex v) {
    IOHIDValueRef val = IOHIDValueCreateWithIntegerValue(NULL, e, mach_absolute_time(), v);
    IOReturn r = IOHIDDeviceSetValue(hub, e, val);
    CFRelease(val);
    return r == kIOReturnSuccess ? 0 : -1;
}

static int set_sensor(int on) {
    if (sensor_state() >= 0 && set_el(report_el, REPORTING_NONE) == 0 && set_el(power_el, on ? POWER_D0 : POWER_D4) == 0)
        return 0;
    close_hub();
    return -1;
}

static int read_lux(double *lux) {
    if (!hub) return -1;
    uint8_t b[64];
    CFIndex len = sizeof b;
    if (IOHIDDeviceGetReport(hub, kIOHIDReportTypeInput, RID, b, &len) != kIOReturnSuccess || len < 7) return -1;
    int o = b[0] == RID ? 1 : 0;   // report ID, sensor state, sensor event, illuminance (int32 LE, x 10^-2 lux)
    int32_t raw = (int32_t)((uint32_t)b[o + 2] | (uint32_t)b[o + 3] << 8 | (uint32_t)b[o + 4] << 16 | (uint32_t)b[o + 5] << 24);
    if (b[o] != STATE_READY || raw < 0) return -1;
    *lux = raw / 100.0;
    return 0;
}

// ---------- power source ----------
static int on_battery(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    CFStringRef s = info ? IOPSGetProvidingPowerSourceType(info) : NULL;
    int bat = s && CFEqual(s, CFSTR(kIOPSBatteryPowerValue));
    if (info) CFRelease(info);
    return bat;
}

static int macos_dims_on_battery(void) {   // System Settings > Battery > Options (pmset lessbright); on by default
    CFDictionaryRef (*prefs)(void) = (CFDictionaryRef (*)(void))dlsym(RTLD_DEFAULT, "IOPMCopyActivePMPreferences");
    CFDictionaryRef all = prefs ? prefs() : NULL;
    CFDictionaryRef bat = all ? CFDictionaryGetValue(all, CFSTR(kIOPSBatteryPowerValue)) : NULL;
    CFTypeRef v = bat ? CFDictionaryGetValue(bat, CFSTR("ReduceBrightness")) : NULL;
    int dims = 1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &dims);
    if (all) CFRelease(all);
    return dims != 0;
}

// ---------- macOS switch: System Settings > Displays > "Automatically adjust brightness" ----------
// CoreBrightness keeps it as the property DisplayBrightnessAuto.
static id cb_client;

static int macos_auto_on(void) {
    if (!cb_client) {
        dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
        Class c = objc_getClass("BrightnessSystemClient");
        if (!c) return 0;
        id o = ((id (*)(id, SEL))objc_msgSend)((id)c, sel_registerName("alloc"));
        cb_client = ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName("init"));
        if (!cb_client) return 0;
    }
    CFTypeRef v = ((CFTypeRef (*)(id, SEL, CFStringRef))objc_msgSend)(cb_client, sel_registerName("copyPropertyForKey:"),
                                                                       CFSTR("DisplayBrightnessAuto"));
    int on = 0;
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) on = CFBooleanGetValue((CFBooleanRef)v);
    else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) { int i = 0; CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &i); on = i != 0; }
    if (v) CFRelease(v);
    return on;
}

#endif   // AUTOBRIGHT_TEST

// ---------- curve: brightness for a light level (log-lux interpolation) ----------
// Targets roughly what Apple ships: dark room ~20-30 %, dim room 35-50 %, office 60-80 %, daylight 90-100 %.
static const double curve_lux[] = {0, 2, 10, 50, 150, 400, 1000, 2500};
static const double curve_bri[] = {0.20, 0.25, 0.35, 0.48, 0.62, 0.76, 0.90, 1.00};

static double curve(double lux) {
    double x = log10(lux + 1);
    int n = sizeof curve_lux / sizeof curve_lux[0];
    if (lux <= curve_lux[0]) return curve_bri[0];
    for (int i = 1; i < n; i++) {
        double x0 = log10(curve_lux[i - 1] + 1), x1 = log10(curve_lux[i] + 1);
        if (x <= x1) return curve_bri[i - 1] + (curve_bri[i] - curve_bri[i - 1]) * (x - x0) / (x1 - x0);
    }
    return curve_bri[n - 1];
}

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------- behaviour ----------
#define CHECK_EVERY 2.0          // s between looks at the macOS switch
#define READ_EVERY 1.0           // s between light readings
#define UP_READS 2               // brighter light counts after this many readings in a row,
#define DOWN_READS 5             // darker light only after this many
#define HOLD_LOG 0.30            // a level you set is kept until the light changes 2x (log10 2 = 0.30)
#define HAND 8.0                 // s after you set it in which that light may still settle (a hand over the sensor)
#define CHANGED 0.012            // found this far from what we set: somebody else changed it (a fine key step is 1.56 %)
#define START_DELTA 0.04         // adjust only when the target is this far away (no hunting)
#define FADE_TICK 0.1            // s per fade step
#define UP_STEP 0.010            // 10 %/s
#define DOWN_STEP 0.005          // 5 %/s
#define QUIET 2.0                // s to keep our hands off after the charger comes or goes: macOS sets the level then
#define BATTERY_DIM 0.845        // macOS dims to 0.70 of the linear brightness: 60 % -> 50 %, 31 % -> 24 % on the slider.
                                 // One factor is close enough: within START_DELTA at every level

static int active = -1;          // follows the macOS switch (-1 = not checked yet)
static int sleeping, armed, first_look, fading, failures, battery = -1;
static double next_check, next_read, quiet_until, hub_ready_at;
static double dim = 1;           // what macOS multiplies levels by on the current power source
static double last_set = -1;     // the level we should find (-1 = take it as found)
static double reads[DOWN_READS]; // light readings, newest first
static double light = -1;        // the light level the brightness follows (lux, -1 = none yet)
static double held = -1;         // the level you set, as on AC power (-1 = none: follow the curve),
static double held_light, held_at;   // and the light you set it in, and when
static char debug_path[1024];

static void light_is(double lux) {
    for (int i = 0; i < DOWN_READS; i++) reads[i] = lux;
    light = lux;
}

static void new_reading(double lux) {
    if (light < 0) { light_is(lux); return; }
    memmove(reads + 1, reads, sizeof reads - sizeof reads[0]);
    reads[0] = lux;
    double lo = lux, hi = lux;   // lowest of the last UP_READS, highest of the last DOWN_READS
    for (int i = 1; i < DOWN_READS; i++) {
        if (i < UP_READS) lo = fmin(lo, reads[i]);
        hi = fmax(hi, reads[i]);
    }
    if (lo > light) light = lo;
    else if (hi < light) light = hi;
}

static double wanted(void) {
    double c = curve(light);
    if (held >= 0) {
        if (mono() - held_at < HAND) held_light = light;
        // + 5 lux: in a dark room the sensor's last digit alone would be a change of 2x
        double d = log10(light + 5) - log10(held_light + 5);
        // in other light the curve takes over, but the screen never gets brighter because the room got darker, or the reverse
        if (fabs(d) >= HOLD_LOG && (d < 0 ? c <= held : c >= held)) held = -1;
    }
    return fmin((held >= 0 ? held : c) * dim, 1.0);
}

static int power_changed(void) {
    int bat = on_battery();
    if (bat == battery) return 0;
    battery = bat;
    dim = bat && macos_dims_on_battery() ? BATTERY_DIM : 1;
    quiet_until = mono() + QUIET;
    last_set = -1;               // whenever we look at the level next, macOS has changed it
    logmsg("on %s", !bat ? "AC power" : dim < 1 ? "battery: macOS dims the screen, and so do we" : "battery");
    return 1;
}

static void you_set(double level) {
    double lux;
    if (read_lux(&lux) == 0) light_is(lux);   // the light right now: people adjust just after a lamp goes on or off
    fading = 0;
    last_set = level;
    if (light < 0) return;
    held = level / dim;
    held_light = light;
    held_at = mono();
    logmsg("you set %.0f%% at %.0f lux (the curve says %.0f%%)", level * 100, light, fmin(curve(light) * dim, 1) * 100);
}

static void sensor_off(const char *why) {
    if (!armed) return;
    armed = 0;
    logmsg("%s: sensor %s", why, set_sensor(0) == 0 ? "off" : "doesn't answer");
}

static void set_active(int on) {
    if (on == active) return;
    active = on;
    held = light = last_set = -1;
    fading = 0;
    if (!on) sensor_off("macOS auto-brightness off");
    logmsg(on ? "macOS auto-brightness on: following the light sensor" : "macOS auto-brightness off: idle");
}

static double tick(void) {       // one look at everything; returns the seconds until the next
    double now = mono(), cur, lux;
    if (sleeping) return READ_EVERY;
    if (now >= next_check) {
        next_check = now + CHECK_EVERY - 0.1;
        set_active(macos_auto_on());
    }
    if (!active) return CHECK_EVERY;
    if (!screen_on()) {
        sensor_off("screen off");
        fading = 0;
        return READ_EVERY;
    }
    if (!armed) {
        if (now < hub_ready_at) return hub_ready_at - now;
        if (set_sensor(1) != 0) {
            if (failures++ == 0) logmsg("light sensor not found: trying again every 5 s");
            return 5;
        }
        logmsg("screen on: sensor on");
        armed = 1;
        failures = 0;
        light = -1;              // it may be very different now; a level you set is kept if it isn't
        first_look = 1;
        next_read = now + 0.5;
        return 0.5;
    }

    if (get_brightness(&cur) != 0) return READ_EVERY;
    if (now < quiet_until) return quiet_until - now;
    if (last_set < 0 || (first_look && fabs(cur - last_set) < START_DELTA)) last_set = cur;
    first_look = 0;              // the screen just came on: a key press since then is yours, a small difference isn't
    if (fabs(cur - last_set) > CHANGED) {
        if (power_changed()) return QUIET;
        you_set(cur);
    }

    if (now >= next_read) {
        next_read = now + READ_EVERY - 0.05;
        if (read_lux(&lux) == 0) {
            if (failures >= 5) logmsg("light sensor is back");
            failures = 0;
            new_reading(lux);
            if (access(debug_path, F_OK) == 0)   // touch ~/.local/share/autobright/debug to trace every second
                logmsg("debug: lux %.0f (going by %.0f) target %.0f%% display %.0f%%%s%s", lux, light, wanted() * 100,
                       cur * 100, held >= 0 ? " yours" : "", fading ? " fading" : "");
        } else {                 // switched off by another tool, reset or gone: switch it on again
            if (++failures == 5) logmsg("light sensor doesn't answer: trying again every 5 s");
            if (failures >= 5) next_read = now + 5;
            set_sensor(1);
        }
    }
    if (light < 0) return READ_EVERY / 2;

    double target = wanted(), diff = target - last_set;
    if (fabs(diff) < (fading ? 0.004 : START_DELTA)) { fading = 0; return READ_EVERY; }
    if (!fading) logmsg("light %.0f lux: %.0f%% -> %.0f%%", light, last_set * 100, target * 100);
    double next = last_set + clampd(diff, -DOWN_STEP, UP_STEP);
    if (change_brightness(next - cur) != 0) { fading = 0; return READ_EVERY; }
    last_set = next;
    fading = 1;
    return FADE_TICK;
}

#ifndef AUTOBRIGHT_TEST

// ---------- agent ----------
static io_connect_t pm_root;

static void power_cb(void *ref, io_service_t s, natural_t type, void *arg) {
    (void)ref; (void)s;
    switch (type) {
    case kIOMessageCanSystemSleep:
        IOAllowPowerChange(pm_root, (long)arg);
        break;
    case kIOMessageSystemWillSleep:
        sleeping = 1;
        fading = 0;
        sensor_off("sleep");
        close_hub();
        IOAllowPowerChange(pm_root, (long)arg);
        break;
    case kIOMessageSystemHasPoweredOn:
        sleeping = 0;
        hub_ready_at = mono() + 1.5;   // the hub resets in S3
        break;
    }
}

static void power_source_cb(void *ctx) { (void)ctx; power_changed(); }

static void timer_cb(CFRunLoopTimerRef t, void *info) {
    (void)info;
    double s = tick();
    CFRunLoopTimerSetNextFireDate(t, CFAbsoluteTimeGetCurrent() + s);
    CFRunLoopTimerSetTolerance(t, s / 10);
}

static void stop_cb(void *ctx) {
    (void)ctx;
    sensor_off("stopping");
    logmsg("agent stopped");
    exit(0);
}

static int run_agent(void) {
    if (load_ds() != 0) { logmsg("DisplayServices unavailable"); return 1; }
    snprintf(debug_path, sizeof debug_path, "%s/.local/share/autobright/debug", getenv("HOME") ? getenv("HOME") : "");
    logmsg("agent started (follows System Settings > Displays > Automatically adjust brightness)");
    int sigs[] = {SIGTERM, SIGINT};
    for (int i = 0; i < 2; i++) {
        signal(sigs[i], SIG_IGN);      // delivered through the run loop instead
        dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sigs[i], 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler_f(src, stop_cb);
        dispatch_resume(src);
    }
    IONotificationPortRef port;
    io_object_t notifier;
    pm_root = IORegisterForSystemPower(NULL, &port, power_cb, &notifier);
    if (pm_root) CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    power_changed();
    CFRunLoopSourceRef ps = IOPSNotificationCreateRunLoopSource(power_source_cb, NULL);
    if (ps) CFRunLoopAddSource(CFRunLoopGetCurrent(), ps, kCFRunLoopDefaultMode);
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 3600, 0, 0, timer_cb, NULL);   // timer_cb sets the pace
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
    CFRunLoopRun();
    return 0;
}

// ---------- switch (persistent LaunchAgent) ----------
static void paths(char *plist, size_t n, char *self, size_t m, char *dir, size_t k) {
    const char *home = getenv("HOME");
    snprintf(plist, n, "%s/Library/LaunchAgents/" LABEL ".plist", home ? home : "");
    snprintf(self, m, "%s/.local/bin/autobright", home ? home : "");
    snprintf(dir, k, "%s/.local/share/autobright", home ? home : "");
}

static int job_loaded(void) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "/bin/launchctl print gui/%d/" LABEL " >/dev/null 2>&1", getuid());
    return system(cmd) == 0;
}

static int turn_on(void) {
    char plist[1024], self[1024], dir[1024], cmd[2300];
    paths(plist, sizeof plist, self, sizeof self, dir, sizeof dir);
    snprintf(cmd, sizeof cmd, "/bin/mkdir -p '%s' \"$HOME/Library/LaunchAgents\"", dir);
    system(cmd);
    FILE *f = fopen(plist, "w");
    if (!f) { fprintf(stderr, "autobright: cannot write %s\n", plist); return 1; }
    fprintf(f,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "  <key>Label</key><string>" LABEL "</string>\n"
        "  <key>ProgramArguments</key><array><string>%s</string><string>run</string></array>\n"
        "  <key>RunAtLoad</key><true/>\n"
        "  <key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n"
        "  <key>ProcessType</key><string>Interactive</string>\n"
        "  <key>StandardErrorPath</key><string>%s/autobright.log</string>\n"
        "</dict></plist>\n", self, dir);
    fclose(f);
    if (job_loaded()) { printf("on\n"); return 0; }
    snprintf(cmd, sizeof cmd, "/bin/launchctl bootstrap gui/%d '%s'", getuid(), plist);
    int rc = system(cmd);
    printf(rc == 0 ? "on\n" : "failed\n");
    return rc == 0 ? 0 : 1;
}

static int turn_off(void) {
    char plist[1024], self[1024], dir[1024], cmd[1300];
    paths(plist, sizeof plist, self, sizeof self, dir, sizeof dir);
    if (job_loaded()) {
        snprintf(cmd, sizeof cmd, "/bin/launchctl bootout gui/%d/" LABEL " 2>/dev/null", getuid());
        system(cmd);   // the agent powers the sensor off on SIGTERM
    }
    unlink(plist);     // so it does not come back at the next login
    set_sensor(0);
    printf("off\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "status";
    if (!strcmp(cmd, "run")) return run_agent();
    if (!strcmp(cmd, "on")) return turn_on();
    if (!strcmp(cmd, "off")) return turn_off();
    if (!strcmp(cmd, "toggle")) return job_loaded() ? turn_off() : turn_on();
    if (!strcmp(cmd, "status")) { printf(job_loaded() ? "on\n" : "off\n"); return 0; }
    if (!strcmp(cmd, "read")) {
        CFIndex before = sensor_state();
        if (load_ds() != 0 || set_sensor(1) != 0) { fprintf(stderr, "sensor hub or DisplayServices not available\n"); return 1; }
        usleep(500000);
        double lux, b = -1;
        int ok = read_lux(&lux) == 0;
        get_brightness(&b);
        if (before != POWER_D0) set_sensor(0);   // leave the sensor as it was
        if (!ok) { fprintf(stderr, "read failed\n"); return 1; }
        if (on_battery() && macos_dims_on_battery()) dim = BATTERY_DIM;
        printf("light %.1f lux -> curve %.0f%%%s, display at %.0f%% (agent %s, macOS auto-brightness %s)\n", lux,
               curve(lux) * dim * 100, dim < 1 ? " on battery" : "", b * 100, job_loaded() ? "installed" : "not installed",
               macos_auto_on() ? "on" : "off");
        return 0;
    }
    fprintf(stderr, "usage: autobright on | off | toggle | status | read\n");
    return 2;
}

#endif   // AUTOBRIGHT_TEST
