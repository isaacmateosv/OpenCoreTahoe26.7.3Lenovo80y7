// autobright-test: runs the behaviour half of autobright.c (light filter, fades, levels you set, battery, screen off)
// against a simulated screen, light sensor, charger and clock. It touches no hardware.
//
//   clang -O1 -Wall -Wextra -o /tmp/autobright-test tools/tests/autobright-test.c && /tmp/autobright-test [-v]
#define AUTOBRIGHT_TEST
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double T, due;            // the clock, and when the agent runs next (s)
static double panel, room;       // brightness and light (lux)
static int screen = 1, macos_switch = 1, unplugged, hub_works = 1, sensor_powered, verbose;
static int wakeups, fades, your_levels;

static double mono(void) { return T; }
static int screen_on(void) { return screen; }
static int get_brightness(double *b) { *b = round(panel * 1024) / 1024; return 0; }   // the real panel has 1024 steps
static int change_brightness(double d) { panel = fmin(1, fmax(0, round((panel + d) * 1024) / 1024)); return 0; }
static int set_sensor(int on) { if (!hub_works) return -1; sensor_powered = on; return 0; }
static int read_lux(double *l) { if (!hub_works || !sensor_powered) return -1; *l = round(room); return 0; }   // whole lux
static int on_battery(void) { return unplugged; }
static int macos_dims_on_battery(void) { return 1; }
static int macos_auto_on(void) { return macos_switch; }
static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) {
    char s[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    fades += !strncmp(s, "light ", 6) && strstr(s, "->") != NULL;
    your_levels += !strncmp(s, "you set", 7);
    if (verbose) printf("    %8.1f s  %s\n", T, s);
}

#include "../autobright.c"

// ---------- the simulated Mac ----------
// linear brightness at 0, 5, 10 ... 100 % of the slider, as measured on the Yoga 920
static const double scale[] = {0, 0.01729, 0.02305, 0.03314, 0.04467, 0.05908, 0.07637, 0.09654, 0.12104, 0.14914, 0.18156,
                               0.22046, 0.26585, 0.31916, 0.37896, 0.44813, 0.50648, 0.56916, 0.63833, 0.71686, 0.80};
static double linear(double s) { int i = (int)fmin(s * 20, 19); return scale[i] + (scale[i + 1] - scale[i]) * (s * 20 - i); }
static double slider(double l) {
    int i = 0;
    while (i < 19 && l > scale[i + 1]) i++;
    return fmin(1, (i + (l - scale[i]) / (scale[i + 1] - scale[i])) / 20);
}

static void run(double seconds) {    // timers may come up to 10 % late, as the agent allows
    double end = T + seconds;
    while (due <= end) {
        T = fmax(T, due);
        due = T + tick() * (1 + 0.1 * drand48());
        wakeups++;
    }
    T = end;
}

static void boot(double level, double lux) {   // the agent has just started
    T += 1000; due = T;
    panel = level; room = lux;
    screen = macos_switch = hub_works = 1; unplugged = sensor_powered = 0;
    active = battery = -1; armed = first_look = fading = failures = 0;
    next_check = next_read = quiet_until = hub_ready_at = 0;
    dim = 1; last_set = light = held = -1;
    power_changed();
}
static void settle(double lux) { boot(curve(lux), lux); run(20); wakeups = fades = your_levels = 0; }
static void key(double d) { panel = fmin(1, fmax(0, panel + d)); }
static double choose(double level) {           // you press the brightness keys until you are happy
    do { key(level > panel ? 0.0625 : -0.0625); run(0.15); } while (fabs(panel - level) > 0.032);
    return panel;
}
static const char *told_when[] = {"no notification", "notified at once", "notified 0.7 s before"};
static void charger(int in, int told) {        // macOS changes the level; when does the agent hear about it?
    unplugged = !in;
    if (told) power_changed();
    if (told == 2) run(0.7);
    panel = slider(in ? linear(panel) / 0.7 : linear(panel) * 0.7);
}

static int checks, failed;
static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
    checks++;
    failed += !ok;
    printf(ok ? "  ok    " : "  FAIL  ");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    puts("");
}
static int near(double a, double b) { return fabs(a - b) <= START_DELTA; }
#define PCT(x) (100 * (x))

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    srand48(1);

    puts("Steady light");
    settle(120); run(600);
    check(wakeups <= 610 && fades == 0, "10 minutes at 120 lux: %d wakeups, %d fades", wakeups, fades);
    settle(100); for (int i = 0; i < 600; i++) { room = 100 * (0.85 + 0.3 * drand48()); run(1); }
    check(fades <= 1, "light jittering by 15 %%: %d fades in 10 minutes", fades);

    puts("Light that changes");
    settle(8); room = 250; double t = T; while (panel < curve(250) - 0.01 && T < t + 60) run(0.1);
    check(T - t < 8, "8 -> 250 lux: at %.0f %% after %.1f s", PCT(panel), T - t);
    run(20); room = 8; t = T; while (panel > curve(8) + 0.01 && T < t + 60) run(0.1);
    check(T - t < 15, "250 -> 8 lux: at %.0f %% after %.1f s", PCT(panel), T - t);
    for (int s = 1; s <= 4; s++) {
        settle(120); double b = panel, lo = 1; room = 4; run(s); room = 120;
        for (int i = 0; i < 200; i++) { run(0.1); lo = fmin(lo, panel); }
        check(lo == b, "a %d s shadow over the sensor: lowest %.0f %% of %.0f %%", s, PCT(lo), PCT(b));
    }
    settle(400); double worst = 0; for (int i = 0; i < 3600; i++) { room = 400 * pow(5 / 400.0, i / 3600.0); run(1); worst = fmax(worst, fabs(panel - curve(room))); }
    check(worst < 0.06 && fades < 30, "an hour of sunset: never more than %.1f %% off the curve, %d fades", PCT(worst), fades);

    puts("Levels you set");
    double after[] = {0.3, 1, 2, 3, 4, 5, 6, 8};
    for (int i = 0; i < 8; i++) {
        settle(8); room = 250; run(after[i]); double yours = choose(0.60); run(600);
        check(fabs(panel - yours) < 0.002, "%.0f %% set %.1f s after a lamp goes on: %.0f %% ten minutes later", PCT(yours), after[i], PCT(panel));
    }
    double keys[] = {-0.0625, 0.0625, -0.0156, 0.0156};
    for (int up = 1; up >= 0; up--)
        for (int i = 0; i < 4; i++) {
            settle(up ? 8 : 250); room = up ? 250 : 8; run(up ? 4 : 8); key(keys[i]); double yours = panel; run(120);
            check(your_levels == 1 && fabs(panel - yours) < 0.011, "one key press of %+.1f %% while fading %s: stays at %.0f %% (yours: %.0f %%)",
                  PCT(keys[i]), up ? "up" : "down", PCT(panel), PCT(yours));
        }
    for (int up = 0; up < 2; up++) {
        settle(120); room = up ? 900 : 4; run(0.4); double yours = choose(up ? 0.40 : 0.72); run(1); room = 120; run(120);
        check(fabs(panel - yours) < 0.002, "%s sensor just while you set %.0f %%: stays at %.0f %%", up ? "a torch on the" : "a hand over the", PCT(yours), PCT(panel));
    }
    settle(100); panel = 0.75; run(20); room = 150; run(60);
    check(near(panel, 0.75), "75 %% set at 100 lux, now 150 lux: %.0f %%", PCT(panel));
    room = 800; run(60);
    check(near(panel, curve(800)), "then 800 lux: %.0f %%, the curve says %.0f %%", PCT(panel), PCT(curve(800)));
    settle(3); panel = 0.13; run(60); room = 400; run(60);
    check(near(panel, curve(400)), "13 %% set at night, now daylight: %.0f %%, the curve says %.0f %%", PCT(panel), PCT(curve(400)));
    settle(13); panel = 0; run(20); room = 1; run(300);
    check(panel == 0, "screen set to 0 %% at 13 lux, then lights off: %.0f %%", PCT(panel));
    room = 13; run(60); check(panel == 0, "lights on again: %.0f %%", PCT(panel));
    room = 100; run(60); check(near(panel, curve(100)), "then daylight: %.0f %% (curve %.0f %%)", PCT(panel), PCT(curve(100)));
    settle(13); panel = 1; run(20); room = 120; run(300);
    check(panel == 1, "screen set to 100 %% at 13 lux, then a brighter lamp: %.0f %%", PCT(panel));
    room = 2; run(60); check(near(panel, curve(2)), "then lights off: %.0f %% (curve %.0f %%)", PCT(panel), PCT(curve(2)));
    settle(1); panel = 0; run(5); double hi = 0; for (int i = 0; i < 3600; i++) { room = drand48() < 0.5 ? 0 : 3; run(1); hi = fmax(hi, panel); }
    check(hi == 0, "screen set to 0 %% in the dark: stays at %.0f %% for an hour", PCT(hi));

    puts("Start-up and switch");
    for (double l = 0.10; l < 0.5; l += 0.15) {
        boot(l, 400); run(15);
        check(near(panel, curve(400)), "started at %.0f %% in daylight: %.0f %% after 15 s", PCT(l), PCT(panel));
    }
    settle(100); macos_switch = 0; run(5); room = 1000; double b = panel; run(60);
    check(panel == b && !sensor_powered, "macOS switch off: brightness left alone, sensor %s", sensor_powered ? "ON" : "off");
    wakeups = 0; run(60); check(wakeups <= 30, "switch off: %d wakeups a minute", wakeups);
    macos_switch = 1; run(20); check(near(panel, curve(1000)), "switch on again: %.0f %% (curve %.0f %%)", PCT(panel), PCT(curve(1000)));

    puts("Charger (macOS dims the screen on battery by itself)");
    for (int told = 0; told < 3; told++) {
        settle(60); double ac = panel; run(0.4); charger(0, told); double bat = panel; run(60);
        check(your_levels == 0 && fades == 0 && fabs(panel - bat) < 0.002, "unplugged (%s): %.0f %% -> %.0f %%, left alone", told_when[told], PCT(ac), PCT(panel));
        room = 400; run(60);
        check(near(panel, curve(400) * BATTERY_DIM), "still follows the light, dimmed: %.0f %% at 400 lux", PCT(panel));
        charger(1, told); run(60);
        check(your_levels == 0 && near(panel, curve(400)), "plugged in: %.0f %% (curve %.0f %%)", PCT(panel), PCT(curve(400)));
        settle(60); panel = 0.70; run(5); charger(0, told); run(60); bat = panel; charger(1, told); run(60);
        check(near(panel, 0.70) && bat < 0.62, "a level you set survives it: 70 %% -> %.0f %% -> %.0f %%", PCT(bat), PCT(panel));
        settle(60); charger(0, told); run(10); double low = choose(0.55); run(60); bat = panel; charger(1, told); run(60);
        check(bat == low && near(panel, low / BATTERY_DIM), "a level set on battery: %.0f %% stays %.0f %%, plugged in %.0f %%", PCT(low), PCT(bat), PCT(panel));
        settle(8); room = 250; run(4); charger(0, told); run(60);
        check(your_levels == 0 && near(panel, curve(250) * BATTERY_DIM), "unplugged in the middle of a fade: ends at %.0f %%", PCT(panel));
    }

    settle(6); panel = 0.306; run(5); charger(0, 1);
    check(fabs(panel - 0.236) < 0.005, "the simulated charger matches the real one: 30.6 %% -> %.1f %% (measured: 23.6 %%)", PCT(panel));
    double off = 0; int moved = 0;
    for (int l = 5; l <= 100; l += 5) {
        settle(60); panel = l / 100.0; run(20); fades = 0; charger(0, 1); run(60); charger(1, 1); run(60);
        moved += fades; off = fmax(off, fabs(panel - l / 100.0));
    }
    check(moved == 0 && off < 0.005, "levels from 5 to 100 %%, unplugged and plugged in again: %d fades, at most %.1f %% off", moved, PCT(off));

    puts("Screen off, sensor trouble");
    settle(100); screen = 0; run(2); check(!sensor_powered, "screen off: sensor %s", sensor_powered ? "ON" : "off");
    room = 5; run(600); screen = 1; run(12);
    check(sensor_powered && near(panel, curve(5)), "screen on in the dark: %.0f %% after 12 s (curve %.0f %%)", PCT(panel), PCT(curve(5)));
    double soon[] = {0.2, 0.8, 1.2, 1.6, 2.5};
    for (int i = 0; i < 5; i++) {
        settle(100); screen = 0; run(600); room = 5; screen = 1; run(soon[i]); your_levels = 0; key(0.0625); double yours = panel; run(120);
        check(your_levels == 1 && fabs(panel - yours) < 0.002, "a key press %.1f s after the screen comes on: stays at %.0f %% (yours: %.0f %%)", soon[i], PCT(panel), PCT(yours));
    }
    settle(100); screen = 0; run(600); room = 5; panel += 0.02; screen = 1; run(60);
    check(your_levels == 0 && near(panel, curve(5)), "screen on with a slightly different level: not taken for yours, %.0f %%", PCT(panel));
    for (int told = 0; told < 3; told++) {
        settle(100); screen = 0; run(300); charger(0, told); run(300); screen = 1; run(60);
        check(your_levels == 0 && near(panel, curve(100) * BATTERY_DIM), "unplugged while the screen was off (%s): not taken for yours, %.0f %%", told_when[told], PCT(panel));
    }
    settle(100); sensor_powered = 0; run(3); check(sensor_powered, "switched off by another tool: on again within 3 s");
    settle(100); b = panel; hub_works = 0; room = 5; run(60); check(panel == b, "sensor hub gone: brightness left alone");
    hub_works = 1; run(30); check(near(panel, curve(5)), "sensor hub back: %.0f %% (curve %.0f %%)", PCT(panel), PCT(curve(5)));

    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
