# AquaMonitor for ESP32

An ESP32-WROOM-32 reads your five sensors every 5 seconds. The SIM800L supplies mobile data over UART2. The ESP32 signs in with a dedicated Firebase user and sends the latest complete reading over HTTPS once a minute. You can select Wi-Fi for bench tests.

## 1. Check the wiring before power-up

Follow the GPIO numbers printed on your DevKit. Connect all grounds together.

| Signal | ESP32 GPIO | Connection |
| --- | --- | --- |
| pH board PO / analog out | 34 | 10 kΩ from PO to GPIO, 10 kΩ from GPIO to ground |
| TDS analog out | 35 | Direct for a 0–2.3 V SEN0244-compatible output |
| Turbidity analog out | 32 | 10 kΩ from AO to GPIO, 10 kΩ from GPIO to ground. Select A on the board if it has an A/D switch. |
| MQ-135 analog out | 33 | 10 kΩ from AO to GPIO, 10 kΩ from GPIO to ground |
| DS18B20 data | 4 | 4.7 kΩ pull-up from data to 3.3 V. Use 3.3 V, data and GND. |
| SIM800L RXD | 17 (TX2) | For bare SIM800L logic, 1 kΩ in series and 5.6 kΩ from RXD to ground |
| SIM800L TXD | 16 (RX2) | SIMCom's 3.3 V UART circuit uses a 1 kΩ series resistor in this direction too. |

**Check the modem board type.** For a bare SIM800L, the 1 kΩ resistor alone in the picture leaves the RXD level too high. Add the 5.6 kΩ pull-down on the modem side of that resistor. The two resistors bring a 3.3 V high down to about 2.8 V. A breakout with its own level shifter may require different wiring. Check its schematic.

A bare SIM800L needs 3.4–4.4 V at VBAT, typically 4.0 V, with 2 A transmit peaks. Keep the supply leads short and fit the bypass capacitor close to the modem, observing polarity. Keep the 5 V boost output away from bare SIM800L VBAT and ESP32 signal pins. Verify the TDS output range before connecting GPIO 35 directly. The sketch assumes a powered-on modem, an unlocked SIM, a connected antenna and local 2G GPRS service.

## 2. Test the sensors first

1. Extract the ZIP. Open `AquaMonitor/AquaMonitor.ino` in Arduino IDE.
2. In Boards Manager install **esp32 by Espressif Systems 3.3.13**. Select **ESP32 Dev Module** and the correct serial port.
3. In Library Manager install **OneWire** by Paul Stoffregen, **DallasTemperature** by Miles Burton and **ArduinoJson** by Benoit Blanchon. Tested versions are 2.3.8, 4.1.0 and 7.3.2 respectively. The board package supplies the modem and HTTPS code.
4. Leave the settings blank and upload. At **115200 baud** in Serial Monitor you should see a JSON report every five seconds, even with the SIM800L disconnected. Check each sensor before configuring the network.

## 3. Connect the database

1. In the [Firebase console](https://console.firebase.google.com/), create or select your project. Create **Realtime Database** in locked mode. Copy the HTTPS database root URL displayed on its Data tab, including the region if shown.
2. Under **Authentication → Sign-in method**, enable **Email/Password**. Under **Users**, create a dedicated device account with a unique password. Copy its user UID.
3. Open `AquaMonitor/AquaMonitor.rules.json` and replace `DEVICE_UID` with that UID. For a new database paste the resulting JSON under **Realtime Database → Rules** and publish. In a shared project, merge only the device branch, preserve existing rules and check parent permissions. A broad parent grant cannot be revoked by a more restrictive child rule.
4. In **Project settings → General**, copy the Web API key. If needed, register a web app and use the `apiKey` field of its Firebase config. The user and database must belong to the same project.
5. Fill in the following settings at the top of the sketch. Keep your edited copy private.

| Setting | What to enter |
| --- | --- |
| `DATABASE_URL` | Full HTTPS database root, without a data path or .json suffix |
| `FIREBASE_API_KEY` | Project Web API key |
| `DEVICE_EMAIL`, `DEVICE_PASSWORD` | The dedicated Firebase Authentication user's login |
| `APN` | Your operator's internet APN for a data SIM with no separate APN username or password |
| `USE_SIM800L` | Leave at 1 for GPRS. To test on 2.4 GHz Wi-Fi set it to 0 and enter `WIFI_SSID` and `WIFI_PASSWORD` instead of the APN. |

6. Upload again. Look for **Firebase OK (HTTP 204)** in Serial Monitor. In the Firebase console, expand **sensors → esp32_01 → latest**. The device has write access at this exact path. Other apps need their own authorized read rules. No Firebase admin key or legacy database secret is required.

Every successful PUT replaces this one snapshot. The program keeps only the newest reading during an outage and retries with increasing delays. `updatedAt` is the Firebase server's receipt time in Unix milliseconds. The Serial output shows the timestamp placeholder before Firebase fills it in. Reduce data use by increasing `UPLOAD_MS`. The ESP32 stays awake between samples.

## 4. Read and calibrate the values

Each analog channel contains `raw` (12-bit ADC counts), `adc_mV` (ESP32 pin voltage) and `sensor_mV` (estimated sensor output before the divider). Use **sensor_mV** for calibration. The firmware doubles the measured pin voltage for pH, turbidity and MQ-135. It leaves TDS unchanged. A false `adc_in_range` flags the limits of the ADC. A floating input can still appear in range.

| Field | Meaning |
| --- | --- |
| `temperature.c` | DS18B20 temperature in °C. If the probe fails, `valid` is false and the Celsius field is omitted. |
| `ph.value` | Appears after two-point calibration. Check the status if a sample falls outside the buffer range. |
| `tds.estimated_ppm` | Estimate for an SEN0244-compatible module. Keep the DS18B20 in the same water. If the probe fails, `assumed_25C` marks the 25 °C fallback. |
| `turbidity.estimated_ntu` | Local linear estimate between two measured standards. Outside that interval the status changes and the estimate is omitted. |
| `mq135.sensor_mV` | Gas sensor voltage for tracking changes. The MQ-135 responds to multiple gases. Treat it as a relative signal. |

**pH.** Put the probe in a pH 7.00 buffer and wait until the reading settles. Record `ph.sensor_mV` as `PH_A_MV`. Rinse the probe, repeat with pH 4.00 buffer and enter `PH_B_MV`. Use the actual buffer values in `PH_A` and `PH_B` if they differ. Choose buffers that bracket the expected water pH. Upload again and verify against a known buffer.

**Turbidity.** Measure two known NTU standards around your working range. Set `TURB_A_NTU` and `TURB_B_NTU` to their actual ratings, and enter the corresponding `turbidity.sensor_mV` readings in `TURB_A_MV` and `TURB_B_MV`. Re-upload and check a third standard. A two-point approximation is useful over a limited interval. The board's full response can be nonlinear.

**TDS.** The exact board model was unspecified. The default uses DFRobot's SEN0244 curve and temperature compensation. Verify with a reference solution before relying on ppm. If your board has another response curve set `TDS_SEN0244` to `false` for raw and voltage readings only.

**MQ-135.** Allow the heated sensor to stabilize. Winsen specifies an initial preheat over 48 hours for its standard test conditions. Gas-specific concentration needs a known target gas, load resistance and appropriate calibration. The sketch does not calculate a CO₂ concentration or air quality index.

## Troubleshooting

| Symptom | First check |
| --- | --- |
| Serial-only mode | Ensure all fields for the chosen connection have values. Use a Firebase database root URL ending in .firebaseio.com or .firebasedatabase.app. |
| No modem link | Verify power during transmit, common ground, UART direction and SIM lock. Try `MODEM_BAUD = 9600` if your module was fixed at 9600. |
| No data attachment or IP address | Check local 2G coverage, mobile data balance and APN. Test Firebase over Wi-Fi to isolate the modem. |
| Sign-in failed | Verify the Web API key, email/password provider, device login and project. |
| HTTP 401 or 403 on write | Check the UID in the published rules and ensure the configured database belongs to the same project. |
| Temperature invalid | Check GPIO 4, power, ground and the 4.7 kΩ pull-up to 3.3 V. |
| ADC saturated or readings drift | Measure the actual pin voltage, check the divider and compare measurements with other probes removed from the water. |

## Verification and references

The unconfigured sketch and both network configurations compiled for ESP32 Dev Module with Espressif 3.3.13. Simulated inputs checked voltage scaling, calibration, missing-probe handling, the JSON payload, token renewal and failed sign-in handling. Physical readings and live uploads still need verification on your equipment.

- [SIMCom SIM800L hardware design, section 4.1 and Figure 21](https://simcom.ee/documents/SIM800L/SIM800L%28MT6261%29_Hardware%20Design_V1.01.pdf)
- [Espressif ADC ranges](https://docs.espressif.com/projects/arduino-esp32/en/latest/api/adc.html) and [PPP modem example](https://github.com/espressif/arduino-esp32/blob/master/libraries/PPP/examples/PPP_Basic/PPP_Basic.ino)
- [DFRobot TDS reference code](https://wiki.dfrobot.com/sen0244/docs/20305) and [turbidity sensor analog mode](https://wiki.dfrobot.com/sen0189/docs/18001)
- [Winsen MQ-135 characteristics](https://www.winsen-sensor.com/d/files/mq135-%28ver1_6%29---manual.pdf)
- Firebase [authentication](https://firebase.google.com/docs/reference/rest/auth), [database rules](https://firebase.google.com/docs/database/security/rules-conditions) and [REST writes](https://firebase.google.com/docs/database/rest/save-data)

