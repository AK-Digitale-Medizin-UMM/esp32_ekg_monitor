# ESP32 ECG Monitor

The classic ESP32 samples a single ECG lead and sends protocol-v1 JSON packets
to the [PC server](pc-server/README.md), which hosts the API, live viewer, and
recording workflow. The former onboard viewer is retained in `main/viewer.html`
as a backup and is not included in the firmware build.

## Run on the board

1. Follow the [PC server setup](pc-server/README.md) and start it on
   `0.0.0.0:8000`.
2. In `idf.py menuconfig` → **EKG Monitor**, enable **ESP32-WLAN verwenden**
   and leave **Eingebautes Testsignal statt ADC verwenden** off for live ADC input.
   Check that the ingest URL
   is `http://192.168.4.2:8000/api/v1/ingest`, especially with an existing
   `sdkconfig`.
3. Run `idf.py build flash monitor`. Join the open **ECG-Monitor** network
   from the PC and set that Wi-Fi connection's IPv4 address to **192.168.4.2/24**
   (netmask `255.255.255.0`, no gateway or DNS). The ESP32 uses `192.168.4.1`
   and provides DHCP addresses `192.168.4.3`–`192.168.4.17` for other clients.
   The network has no internet access.
4. On a PC with an input firewall, temporarily allow TCP port 8000 on the ECG
   Wi-Fi interface. For example, on NixOS with `wlp3s0`:

   ```bash
   sudo iptables -I INPUT 1 -i wlp3s0 -s 192.168.4.0/24 -d 192.168.4.2 -p tcp --dport 8000 -j ACCEPT
   ```

   Remove the rule after testing with `-D INPUT` in place of `-I INPUT 1`.
5. Join **ECG-Monitor** from another device using automatic IPv4, then open
   **http://192.168.4.2:8000/** and select `esp32-01` (or your configured ID).
   `PC accepted device packet (HTTP 202)` in the serial monitor confirms ingest.
   To check the connection without ADC hardware, enable the built-in test signal
   and look for `PC accepted synthetic packet (HTTP 202)` instead.

To use a shared Wi-Fi network instead, disable **ESP32-WLAN verwenden**, set
the SSID and password, and point the ingest URL at the PC's address on that network.

Use this setup only with synthetic or bench signals. Default AD8232
connections: OUTPUT → GPIO34, LO+ → GPIO32, LO− → GPIO33, 3V3 → 3V3, GND → GND.
This is not a medical device.

Sampling continues while the PC is unreachable. The firmware keeps only the
newest waiting packet, so the stream resumes with fresh data and sequence
numbers reveal gaps.
