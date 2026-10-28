# Problem Memo -- The Krusty Krab (Parker Ellmann, Jordan Gama)

## The User

Owners of self-service roadside booths that operate on honor system payments.

## The Problem

Honor system payment methods are inherently risky because people can be dishonorable. A single thief could steal the booth's entire inventory without consequence. This has an obvious monetary impact for the shop owner, and they may choose to close the booth entirely after too many losses. Some sources report losses due to theft as high as 15% in high-traffic locations.

## Why a Device

A device could provide around-the-clock monitoring and security. It is active during high and low activity hours. Like any other security system, it is hands-off as soon as it is activated.

## The Sensors

The system must detect 1) if produce has been taken, and 2) if payment has been deposited. The fundamental logic of the system depends on how much time passes between these two events. A simple scale could detect if the weight of produce decreases by an expected amount. An infrared sensor, like those used for garage doors, could detect when cash has been deposited into the box, as the money disrupts the beam passing to the transmitter.

## The Mechanisms

The first mechanism we expect to use is interrupt-driven I/O. The vast majority of the time, the sensors won't detect any events, so an interrupt system will reduce the noise the system has to process and the number of read/writes where things can go wrong. The second mechanism is using a multi-process architecture. The goal is to separate sensors into separate processes so a critical failure with one does not kill the whole system. A supervisor can monitor processor health and perform process restarts as necessary, making the system more robust.

## The Risk

Calibrating the system so that it cannot be easily gamed will be difficult. For example, handling cases where thieves put leaves in the deposit box or replace produce with something of equal weight. Timing the system's response will also be difficult to calibrate. A paying customer should not be punished for taking too long to pull cash out of their wallet, but a thief should not be halfway down the block before the system responds. Placing the device outside also comes with risks, such as high winds or rain damaging sensors or causing false positives or power loss.
