# Problem Memo -- The Krusty Krab (Parker Ellmann, Jordan Gama)

## The User

A grower who sells bouquets from an unattended roadside flower stand that runs on the honor system. Customers take a bouquet and push cash through a one-way slot into a locked box. Nobody staffs the stand, so the owner only finds out what happened at the end of the day, by counting what's left on the shelf and what's in the box.

## The Problem

The honor system only works when people are honest. One person can walk off with a bouquet, or the whole shelf, and nothing records it. The owner sees a gap between stock and cash but can't tell when it happened, whether it was one theft or many, or whether the count was simply wrong. Some sources put losses from theft as high as 15% at high-traffic stands, and an owner who keeps losing stock may close the stand for good.

## Why a Device

Thefts happen when nobody is watching: early in the morning, late in the evening, on a slow afternoon. Something has to be physically at the stand and awake the whole time, sensing the shelf and the cash box directly. A phone app can't do this. It can't weigh the shelf or see into the cash box, and it only runs while someone is holding the phone. The owner wants a record that builds up on its own and can be read later.

## The Sensors

A load cell with an HX711 amplifier sits under the shelf and reports how much weight leaves it, which tells us that a bouquet was taken. A PIR motion sensor inside the cash box fires when something drops through the slot, which tells us that a payment was made. Neither sensor means anything alone. The decision comes from pairing them in time: a take with a deposit close to it is PAID, a take with no deposit inside the payment window is UNPAID, and a deposit with no take is a DONATION. If either sensor is faulted during a take, the verdict is UNKNOWN, so a broken sensor is never reported as theft.

## The Mechanisms

**Interrupt-driven I/O (B):** the stand is idle almost all the time, so the sensor processes sleep until the kernel reports an edge on their GPIO line instead of polling. `make pollbench` measures this against a polling build of the deposit sensor (evaluation #4 in DESIGN.md). **Multi-process architecture with a supervisor (E):** each sensor runs in its own process under a supervisor, so an unplugged sensor or a crashed process degrades the stand instead of stopping it, and the supervisor restarts it. As the design developed, we also added a crash-safe append-only event log (D) and real-time scheduling for the scale's timing-critical reads (C). [DESIGN.md](DESIGN.md) covers all four.

## The Risk

The biggest risk is making the stand hard to fool without punishing honest customers. A thief can drop leaves or paper through the slot, or swap a bouquet for something of the same weight, and our sensors can't tell the difference. The payment window is a balance: too short and a customer still digging for cash gets flagged, too long and a thief is gone before the verdict. The stand also lives outdoors, where wind, rain and power cuts can cause false readings or stop it entirely.
