.. _hardware_triggering:

===================
Hardware Triggering
===================

HackRF transmit and receive operations can be synchronized with another HackRF or with other external equipment by using the trigger input and output. Triggering provides time synchronization with error of less than one sample period.

HackRF Pro has two configurable SMA ports, P1 and P2, which can be set up to provide both clock synchronization and triggering.

HackRF One has CLKIN and CLKOUT ports for clock synchronization, but hardware triggering requires opening the case to access the P28 header.

Clock Synchronization
~~~~~~~~~~~~~~~~~~~~~

When triggering one HackRF from another, it is often desirable to first ensure that the two devices share a common frequency reference. This has an added benefit of grounding the HackRFs to each other, eliminating one of the wires required for triggering. See :ref:`External Clock Interface <external_clock_interface>` for instructions.

Either HackRF may serve as the clock source for the other regardless of which is providing the trigger output.

Usage
~~~~~

Use ``hackrf_info`` to discover the serial numbers of both HackRFs. Using the serial number of the HackRF to be triggered, use ``hackrf_transfer -H`` to set up a triggered operation. For example:

* ``hackrf_transfer -H -d <serial number> -a 0 -l 32 -g 32 -r rx1.cs8``

With ``-H``, ``hackrf_transfer`` prints "Waiting for trigger..." to standard error after a successful start if the host has not yet transferred any data. The message reports the host's transfer status. It does not confirm that a trigger edge has reached the device.

In another terminal, use the serial number of the triggering HackRF One to initiate an operation to take place at the same time as the triggered operation. For example:

* ``hackrf_transfer -d <serial number> -a 0 -l 32 -g 32 -r rx2.cs8``

On HackRF One, no special argument is required to activate the trigger output. On HackRF Pro, first configure the desired SMA port as ``trigger_out`` using ``hackrf_clock``.

Both ``hackrf_transfer`` commands will start sampling RF signals at the same time, accurate to less than one sample period.


Additional Devices
~~~~~~~~~~~~~~~~~~

Multiple HackRFs may be triggered by a single HackRF. Ensure that all the devices share a common ground and then connect one device's trigger output to the trigger inputs of the other devices (with jumpers connected via a breadboard, for example).

Equipment other than a HackRF may be connected to a HackRF's trigger input or output. The trigger signal is a 3.3 V pulse that triggers on the rising edge.

HackRF Pro Triggering Requirements
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Use ``hackrf_info`` to find the serial number of the HackRF Pro. Replace ``SERIAL`` with that number in the examples below.

By default, P1 is the clock input and P2 is the clock output. Configure the port you intend to use before connecting the trigger source. To use P1 as the trigger input, run::

    hackrf_clock -d SERIAL --p1 trigger_in

Alternatively, to keep P1 available for an external clock, use P2 as the trigger input::

    hackrf_clock -d SERIAL --p2 trigger_in

Connect the trigger source to the selected port and ensure that the source and the HackRF Pro share a common ground.

.. note::

    A floating trigger input can cause unintended triggers. If a capture starts immediately with ``-H``, check that the source drives the selected input low between pulses.

Testing HackRF Pro with an External 1 PPS Signal
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Use a source that provides one 3.3 V pulse per second (1 PPS), such as a GPS receiver with a compatible PPS output. Run the following Bash commands in an empty directory to avoid overwriting existing captures.

First, capture ten files without hardware triggering::

    for i in {1..10}; do
        hackrf_transfer -d SERIAL -r "normal_$i.cs8" -s 10000000 -n 1000000
    done

Repeat the test with hardware triggering enabled::

    for i in {1..10}; do
        hackrf_transfer -H -d SERIAL -r "triggered_$i.cs8" -s 10000000 -n 1000000
    done

Each file contains 1,000,000 complex samples at 10 MS/s, or 100 ms of signal. Without ``-H``, each capture takes about 100 ms plus overhead.

With ``-H``, each invocation waits for a rising edge before sampling. The first wait depends on when the loop starts. If the receiver is ready before each subsequent pulse, captures start about one second apart. The reported elapsed time includes the wait. Each file still contains only 100 ms of signal.

For multi-receiver applications, a common trigger aligns the start of each capture. To keep the sample clocks synchronized throughout the capture, see :ref:`External Clock Interface <external_clock_interface>`.

HackRF One Triggering Requirements
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

To connect two HackRF Ones for triggering you will need:

    * a male-to-male jumper wire for 0.1" pin headers
    * an SMA cable for clock synchronization or a second jumper wire

.. _open_your_hackrf_one:

Open Your HackRF One
~~~~~~~~~~~~~~~~~~~~

If your HackRF Ones are not bare boards, you will need to open up their cases to access the pin headers on the HackRF Ones. Each HackRF One case has small plastic clips holding it together. These clips may be damaged when the case is opened, but typically the case can still be used after such damage. Please follow the instructions in `this video <https://www.youtube.com/watch?v=zuXJtpTSEJM>`__ by `Jared Boone <https://twitter.com/sharebrained>`__ to open your HackRF One cases.


Identify the Trigger Pins
~~~~~~~~~~~~~~~~~~~~~~~~~

HackRF One has four normally-populated pin headers, three of which are arranged in a 'C' shape. On the circuit board these are marked P28, P22, and P20. P28 is the header nearest to the center of the board. Locate pins 15 (trigger output) and 16 (trigger input) on header P28.

.. image:: ../images/trigger-pins.png
	:align: center


Connect the Trigger Output to the Trigger Input
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

First ensure that the two devices share a common ground. This may be accomplished by connecting one's CLKIN to the other's CLKOUT as recommended above. Alternatively, connect a jumper wire from P28 pin 2 on one HackRF One to P28 pin 2 on the other HackRF One.

Next use a jumper wire to connect P28 pin 15 (trigger output) on one HackRF One to P28 pin 16 (trigger input) on the other HackRF One.


References
~~~~~~~~~~

HackRF's trigger mechanism was contributed by the authors of `Synchronisation of Low-Cost Open Source SDRs for Navigation Applications <http://spcomnav.uab.es/docs/conferences/Bartolucci_NAVITEC_2016.pdf>`__ which provides details about the implementation and background.
