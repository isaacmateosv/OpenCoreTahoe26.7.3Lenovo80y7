# Automatic brightness from the real light sensor

**What you get:** System Settings › Displays › **Automatically adjust brightness** works again, driven by the Yoga 920's real ambient light sensor, by the `autobright` login agent (`tools/autobright.c`, installed by `tools/install-tools.sh`).

## Why macOS can't do it alone

- The light sensor sits in the ITE sensor hub (`SHUB`, on I2C), next to the accelerometer: HID sensor page usage `0x41`, input report 2, illuminance in units of 0.01 lux. It is in the middle of the top bezel, by the webcam.
- macOS reads light only from an SMC light sensor. Here that is the fake `SSDT-ALS0` device (through `SMCLightSensor.kext`), which says 300 lux once a second, always. macOS's own auto-brightness does run (`corebrightnessdiag status-info` reports `BLControlAlsSupported = true`), but for the same light it always works out the same level.
- So with the switch on, macOS simply holds your last level. It even undoes plain `DisplayServicesSetBrightness` changes within about a second (measured: a change to 30 % faded back to 46 %).

## Why the real light isn't passed on to macOS

- **It would be further off.** For built-in displays, macOS (`DisplayALSManager` in CoreBrightness) draws a straight line from lux to linear brightness and moves it with every adjustment you make. A copy of that formula reproduces the 49 learning steps found in this Yoga's system log exactly. Run over 90 logged brightness adjustments with the real light, it missed the level chosen next by 22 points on average (21 with the light rescaled to suit a straight line). The agent missed it by 17.
- **It would need root.** VirtualSMC refuses SMC writes from a normal user. CoreBrightness has an override of its own (`AABSensorOverride`), but the module that runs built-in Mac displays ignores it.
- Side effect of the constant 300 lux: on the charger, macOS holds the panel at 80 % of its linear brightness below 1000 lux and lifts that limit up to 2000 lux, so the last bit of brightness for direct sunlight is never used.

## How the agent works

- It follows the System Settings switch (CoreBrightness property `DisplayBrightnessAuto`): on = follow the sensor, off = idle with the sensor powered off.
- It changes brightness with `DisplayServicesSetBrightnessSmooth(display, delta)`, the relative call the brightness keys use, which macOS keeps as a user adjustment.
- Curve (log of lux): dark room about 20-30 %, dim room 35-50 %, office 60-80 %, daylight 90-100 %. It starts from the curve at login and when you turn the switch on.
- **Your own level wins.** A level you set (keys, Control Center), also in the middle of a fade, is kept while the light stays similar, with the screen off and on again too. Once the light changes by 2x, the curve takes over, except where that would go the wrong way: the screen never gets brighter because the room got darker, or the reverse. Set to 0 %, it stays at 0 % when the lights go off. Your level is not carried over to other light: in a month of logs that was further off than the bare curve.
- **Shadows don't count.** Brighter light counts after 2 readings in a row, darker light only after 5 (one reading per second). Fades run at 10 % per second up and 5 % per second down.
- **Battery:** macOS dims the screen itself when you unplug the charger ("Slightly dim the display on battery": 60 % becomes 50 %, 31 % becomes 24 %) and undoes it when you plug it in. The agent doesn't mistake that for you, and dims its own levels by the same amount.
- The sensor is read once a second with no interrupts, only while the agent is active and the screen is on. It is powered off with the screen and re-armed when the screen is back on; dark wakes are left alone. If the sensor hub stops answering, the brightness stays put and the log says so.
- Cost: 0.08 % of one core with the screen on (measured over 20 s).

Measured light levels: covered 1-3 lux, a dim room 10-20 lux, a phone flashlight about 200 lux.

## Commands

```bash
tools/install-tools.sh             # builds autobright and installs the login agent
~/.local/bin/autobright read       # lux, curve value, brightness, state of the switch
~/.local/bin/autobright off        # remove the login agent (on = install it again)
~/.local/bin/hubsensor light 15    # raw lux for 15 s
```

The log is `~/.local/share/autobright/autobright.log`; `touch ~/.local/share/autobright/debug` adds a line per second. The LaunchAgent is `org.yoga920.autobright`.

## Test

`tools/tests/autobright-test.c` runs the agent's behaviour against a simulated screen, light sensor, charger and clock. It touches no hardware:

```bash
clang -O1 -Wall -Wextra -o /tmp/autobright-test tools/tests/autobright-test.c && /tmp/autobright-test
```
