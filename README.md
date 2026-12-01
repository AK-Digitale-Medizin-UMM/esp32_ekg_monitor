# ESP32 ECG Monitor

The classic ESP32 samples a single ECG lead and sends protocol-v1 JSON packets
to the [PC server](pc-server/README.md), which hosts the API, live viewer, and
recording workflow. The former onboard viewer is retained in `main/viewer.html`
as a backup and is not included in the firmware build.

## Run on the board

1. Follow the [PC server setup](pc-server/README.md) and start it on port 8000.
   The ESP32 must be able to reach that port over the local network.
2. From the firmware root with ESP-IDF v6.1 loaded, run `idf.py menuconfig`.
   Under **EKG Monitor**, set the 2.4 GHz Wi-Fi SSID and password and enter
   `http://<PC-LAN-IP>:8000/api/v1/ingest`. Use the PC's LAN IP, not `localhost`.
   Enable **Eingebautes Testsignal statt ADC verwenden** for the first check.
3. Run `idf.py build flash monitor` (add `-p PORT` before `build` if needed).
4. Open **http://localhost:8000/** on the PC and select `esp32-01` (or the
   configured device ID). The built-in test signal arrives under the ESP32's
   device ID; there is no need to start the PC's synthetic source.
5. Restart the PC server and verify the live trace resumes.

Use this setup only with synthetic or bench signals. For bench ADC input,
disable the test signal in menuconfig. Default AD8232
connections: OUTPUT → GPIO34, LO+ → GPIO32, LO− → GPIO33, 3V3 → 3V3, GND → GND.
This is not a medical device.

Sampling continues while the PC is unreachable. The firmware keeps only the
newest waiting packet, so the stream resumes with fresh data and sequence
numbers reveal gaps.
