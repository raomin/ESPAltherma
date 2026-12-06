# Troubleshooting

## Where to look first

The **Diagnostics** tab of the web interface shows the event history (restarts and their cause, network drops, dated), the heat pump survey and the log. The log is also published on the MQTT topic `espaltherma/log`, and printed on the USB serial port (115200 bauds). You can see the MQTT messages in Home Assistant through Settings → Devices & services → MQTT → Configure → Listen to a topic `espaltherma/#`, or with:

```bash
$ mosquitto_sub -v -t "espaltherma/#"
```

## No heat pump answered, 'Time out! Check connection', 'Wrong CRC on registry...'

This means that the communication is wrong. Usual suspects:

1. Un-connected GND: whatever you do, the GND of the ESP should always be connected to the GND of the Altherma. So, if you power your ESP with a USB charger (or your computer), make sure you also connect the GND from the ESP to your GND of the Altherma.
2. If not GND, then it's always the Dupont cable. A faulty dupont cable is a VERY COMMON cause of issue. You can have a perfectly looking cable, they are not the best to do connection on the X10A connector (although much more common than an EH JST 5pin). So, change your cable. You can also use a common 2.54 female long header, plug it to the X10A connector and then your dupont cable to the long pins of the header.
![pic of header](images/header.png)
3. RX and TX swapped, or other pins than the ones set in Settings → Heat pump connection.
4. Long wires. Several jumper wires in a row next to the unit's inverter pick up noise: keep them short (20 cm is fine, 60 cm was too much on one installation), or twist the four together. The event history tells when it happens: *X10A: a stray byte dropped before a reply (noise on the line)* means the replies are still read, but the line is not clean.

Once fixed, click **Detect again** in Setup → Heat pump.

## The board restarts or drops off the network

Open Diagnostics → Event history: it tells why the board restarted (power, crash, watchdog, Wi-Fi lost for too long...). A weak 5V from the X10A is a common cause: on M5 boards, the supply voltage is shown in the Values tab. Power the board from a USB charger in that case (and keep the GND wire).

After a crash, the history also has two lines, `Crash in task ... at ..., cause ..., address ...` and `Crash calls: ...`: the task that crashed and the calls that led there, as addresses. Copy both in an issue with the firmware version and your board: they are looked up in the `firmware-elf.zip` of that release (`xtensa-esp32-elf-addr2line -pfiaC -e <board>.elf <addresses>`).

A weak Wi-Fi signal is the other one: the System tab shows it in dBm. An ESP32 board with an external antenna connector, or a repeater near the heat pump, usually fixes it. ESPAltherma moves to the strongest access point of your network by itself, opens its setup network when the Wi-Fi is gone, and goes back to the previous firmware if an update cannot get back online.

## Note on voltage

The serial port of X10A is TTL 5V, where the ESP32 is 3.3V. Your ESP32 might not be 5V tolerant. If you want to play it safe, you should use a level shifter to convert Daikin TX - RX ESP line from 5V to 3.3V.

In practice, I had no problem connecting an ESP32 without level shifters. I also had no issue powering the ESP32 from the 5V line of the X10A. On my Daikin Altherma, 5V is provided by a 7805 with a massive heat sink, plus, there are not many clients for it on the board and the ESPAltherma running on my ESP32 consumes 70ma.

Some users reported that a ROTEX did not have a stable 5v that could be used to power the ESP32. If so, you would need to rely on an external 5V power supply (eg a regular USB charger) to power the ESP32.

## Older heat pumps (S protocol)

Older Altherma heat pumps (around 2010 or before) use the older S protocol. ESPAltherma detects it by itself. If it does not, choose the `PROTOCOL_S` (or `PROTOCOL_S_ROTEX`) model from the full list in Setup → Heat pump.

## Altherma 4 (EPSK outdoor units)

The X10A connector is on the A1P switch box of the indoor unit, and the unit answers like the R32 generation, so ESPAltherma recognises it (its hydro board is the same for every model) and reads the outdoor unit, the leaving water, the flow and the pressure. Some values are not on this port: the return water is measured in the outdoor unit ("Inlet water temp. (water heat exchanger)"), and the room and hot water tank temperatures are read by the user interface. The Altherma 4 also has an official local interface, Modbus TCP on the indoor unit's RJ45 port (through the HomeHub, or directly with recent firmware), which gives those values. Reports from Altherma 4 owners are welcome: the definition was built from what owners read, not from a Daikin definition.

## Altherma HT (EKHBRD hydrobox)

The high temperature Altherma (an EKHBRD011-016 hydrobox on an ERRQ or ERSQ outdoor unit) has no X10A. It has two service ports with the same five pins as X10A (V+, TX, RX, NC, GND), both called X41A, and they give different values:

- **On the outdoor unit** (X41A on its main board, A1P): the leaving and return water, the outdoor air, the outdoor unit's R410A stage (pressures, discharge, suction and liquid temperatures, fan, expansion valves, compressor, defrost, errors) and the hydrobox's state and error. This is the port for the drawing, and the one where ESPAltherma also catches the frames the hydrobox and the outdoor unit exchange (pump speed, inverter, tank temperature): see [the DIII reader](diii.md). The definition is "Altherma(HT ERRQ-ERSQ outdoor unit 11-16kW)", recognised automatically by the shape of its replies. The outdoor unit gives the water temperatures in a block it only answers when asked with the hydrobox's address: ESPAltherma reads the address and asks that way by itself. Leave the board outside the casing or use a long cable: the outdoor unit's metal case blocks the WiFi.
- **On the hydrobox** (X41A on its inverter board, A5P on single phase units, A4P on three phase ones): the values of its own refrigerant stage (R134a), no water temperature. Three definitions read that board: "Altherma(HT EKHBRD-ERRQ series 11-16kW)", chosen automatically, gives the low pressure, the compressor frequency, the expansion valve, the 4-way valve, the switch box fan and the inverter currents; "Altherma(HT EKHBRD-ERRQ series 11-16kW protocol S)", chosen from the list, uses the older protocol on the same port and gives both pressures and the discharge and liquid temperatures instead; "Altherma(HT EKHBRD-ERRQ series 11-16kW protocols I and S)", chosen from the list too, reads both in one pass: everything of the first, plus the high pressure and the discharge, fin and liquid temperatures of the second. Pressures are converted to R134a saturation temperatures.

Both boards can be read at once with two ESPAltherma boards: give the second one its own base topic in Settings → MQTT output. Mapped by owners on [issue #95](https://github.com/raomin/ESPAltherma/issues/95).

## Readings that stop for a few minutes: "Heat pump restarting" in the event history

When the unit restarts (its user interface does it after a change of field settings, and after a power cut), its board goes on answering for about two minutes, with zeros in place of most values. ESPAltherma keeps those polls back: nothing is published, Home Assistant and the page keep the last readings, and the event history says *Heat pump restarting* then *Heat pump back*. It tells from registry 0x00, the outdoor unit's identification, which loses its content for as long as the restart lasts. After five minutes the readings follow what the unit answers again, whatever it is (an outdoor unit without power answers zeros for good). Units read with protocol S have no such registry and are read as before, and so is a board that starts together with the unit: it has not seen that registry complete yet.

## A value is always 0 (or OFF)

The definitions contain values for a range of products. It is possible that some of the values are not implemented in your specific heat pump. The Values tab shows the current reading of each value: use it to see which ones your unit really reports. If it says 'conv XXX not avail.' it is that I did not implement this specific conversion of value. If you need this value, create an issue and I'll implement it.
