.. SPDX-License-Identifier: GPL-2.0-only

Kernel driver iio-fan
=====================

Supported devices: any fan whose speed is set by an IIO output channel.

Author: Joseph Telaak <joseph@telaak.dev>

Description
-----------

Some fans don't take a PWM: their speed follows an analog output, such as
a DAC feeding a fan controller's speed input, or a digital potentiometer
that sets the output voltage of the regulator powering the fan. This
driver controls such a fan through the IIO output channel named in its
``io-channels`` property, and through an optional ``fan-supply`` regulator.

The speed is a value from 0 to 255, as for a PWM fan. It is scaled onto
the channel's raw range, which the channel provider must report, so 255
is the channel's largest value. With a ``fan-supply``, 0 turns the
supply off and any other value turns it on, after the speed is set.
Without one, 0 sets the channel to its lowest value.

At probe, the fan runs at full speed until the thermal framework or user
space sets another speed. With ``cooling-levels`` in the device tree,
the fan is also a thermal cooling device, with one cooling state per
level, as in pwm-fan.

Sysfs entries
-------------

=============== ======= =================================================
pwm1		rw	fan speed, 0 to 255; 0 turns fan-supply off
=============== ======= =================================================
