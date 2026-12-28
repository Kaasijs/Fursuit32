<p align="center"><img src="https://kaasijs.github.io/Fursuit32/title.png" width="450"></p>

# Welcome to Fursuit32! 🐾
this is a hobby project of mine that provides an 'easy' confgurable ESP32 interface.
Fursuit32 uses Bluetooth Low Energy (BLE), allowing you to configure and customize how you interact with for example lights and/or fans in your fursuit. It can also drive up to 4 SK6812 RGBW LED strips, each with a colour wheel and effects.

# Requirements
- ESP32
- Arduino IDE 2.3.6+
- A BLE-compatible browser (recommend Bluefy)
- Some knowledge of c++, HTML and aurdino IDE would come in handy

# Setup
1. Install Arduino IDE 2.3.6 or newer.
2. Open the Arduino IDE and install the ESP32 boards through the Board Manager.
3. Connect your ESP32 and select the correct board and USB/COM port.
4. Flash the Fursuit32 firmware to your ESP32.
5. Open the Fursuit32 web interface in a browser that supports BLE. On iOS, Bluefy is one supported option.
6. Connect to your Fursuit32:
6.1. On first boot it might take a few trys. the closer the better. when connected it will ask you to configure your pins to sliders. you can wire an LEDS to GPIO 25 and 26. and combine the 2 pins for an LED slider. you can put them in the eyes or paws or where ever you like :3
6.2. You can customize the name and images by pressing **Settings**.
7. Customize it to your needs and have fun!

# Pins
You can use GPIO 0-2, 4, 5, 12-19, 21-23, 25-27, 32 and 33, 16 at a time on sliders. GPIO 3 is left to the USB chip, 6-11 are wired to the flash and 34-39 can't drive anything (35 reads the battery).

Some pins have a second job, so use them last:

| Pin | Watch out for |
|---|---|
| GPIO 0 | Boot mode pin. If your wiring pulls it low at power-on, the board waits for an upload instead of starting. |
| GPIO 1 (TX) | Sends boot messages at power-on, so whatever is on it may flicker or twitch. Unplug it if uploading fails. |
| GPIO 2 | Onboard LED on the D1 mini32. If your wiring pulls it high, uploading fails. |
| GPIO 5, 12, 15 | Read at power-on. GPIO 12 pulled high stops the board from starting. |

The web page only works with the current sketch, so flash it again after an update. The sketch no longer prints to the Serial Monitor.

# LED strips (SK6812 RGBW, 3 pin)
In **Settings** press **+ Add strip**, name it and pick its data pin and number of LEDs (up to 150). You can add 4, each on its own pin. Every strip gets its own card: pick a colour on the ring, or a warm to cold white on the slider beside it, then an effect (Static, Rainbow, Chase, Theater or Blink). The strips have one white LED, so warm and cold are made by adding a little amber or blue to it.

## Wiring (read before plugging in)
| Item | What |
|---|---|
| Strip power | 5V boost converter from the LiPo, 1 A or more. If it is adjustable, set it to 5.0V with a multimeter **before** connecting anything. |
| ESP32 power | Keep your current supply, or feed the board's 5V/VCC pin from the converter. Never put 5V or the raw LiPo on 3V3, and never power the strip from 3V3. |
| Ground | Strip, converter and ESP32 grounds all joined. |
| Capacitor | 1000 µF (6.3V+) across the strip's 5V and GND. + leg to 5V. |
| Data | One data pin per strip (GPIO 23 is a good one) → level shifter → 330-470 Ω resistor → DIN. Avoid GPIO 0-2, 5, 12, 14 and 15. |
| Switch | If you add one, put it in the strip's +5V wire, never in GND. |
| Battery | A protected LiPo cell. |

**Level shifter (74AHCT125):** pin 14 to the strip's 5V (after the switch), pin 7 to GND, pin 1 to GND, pin 2 from the data pin, pin 3 through the resistor to DIN. Tie pins 4, 5, 9, 10, 12 and 13 to GND, and put 100 nF across pins 14 and 7. Wiring data straight to the strip often works too; if you get flicker or wrong colours, add the shifter. Without it, don't switch the strip off while the ESP32 is on.

Connect GND first, then power, then data.

## Power
The firmware limits the colour current of all strips together to 500 mA (`STRIP_MAX_MA` in the sketch). Each LED draws up to about 1 mA extra, even when off. At the limit one 150 LED strip takes about 1-1.2 A from the battery, and four of them about 2 A (dark LEDs alone draw up to 0.6 A), so check your cell and converter can do that. The limit is split evenly between the strips you added. Two strips wired to the same data pin draw double: halve `STRIP_MAX_MA`.

If red shows up as green, your strip uses a different colour order: change `WIRE_ORDER` in the sketch.

# Setup NFC with Bluefy and Fursuit32
Write this: bluefy://open?url=https://kaasijs.github.io/Fursuit32/ URL to a NFC hide it in your suit and your done!
