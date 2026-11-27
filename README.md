# Smart Shelf Tilt Warning System — Node.js Dashboard

A web dashboard for monitoring shelf tilt (pitch and roll), load weight, and controlling the shelf barrier servo.

This project uses only built-in Node.js modules, so you do not need to install any external dependencies. It requires **Node.js version 18 or later**.

## Getting Started

Follow these steps to run the dashboard:

```bash
cd smart-shelf
npm start
```

Or run the server directly:

```bash
node server.js
```

Then open your browser and visit:

```text
http://localhost:3000
```

### Environment Variables

You can use these environment variables to configure the server:

- `PORT=3000` — sets the server port.
- `API_KEY=your_secret_key` — enables API key protection.

If `API_KEY` is set, every request to `POST /api/telemetry` must include the `x-api-key` header.

## Sensor Simulation

You can run the dashboard without an ESP32.

When no ESP32 is connected, the server uses a built-in sensor simulator. You can select one of three conditions from the **Simulation** dropdown in the top-right corner:

- **Normal** — the shelf is in a safe condition.
- **Warning** — the shelf is slightly tilted or has a high load.
- **Danger** — the shelf has reached a dangerous condition.

This feature allows you to test the dashboard before connecting the hardware.

## Project Structure

```text
server.js          HTTP server, REST API, SSE, simulator, and threshold logic
public/index.html  Dashboard layout
public/style.css   Dashboard styles
public/app.js      Frontend logic (gauges, SVG charts, sliders, and history)
data/settings.json Automatically created when you save threshold settings
```

## Status Detection

The system uses shelf tilt and load weight to determine its current condition.

| Parameter | Warning | Danger |
|---|---|---|
| Pitch / Roll | >= Warning Threshold | >= Danger Threshold |
| Load Weight | >= 80% of Maximum Load | > Maximum Load |

When the system detects a **Danger** condition while automatic mode is enabled, the servo barrier closes automatically and the incident is recorded.

The barrier can automatically open again after the shelf stays in a **Safe** condition for 15 seconds. This only applies when the barrier was closed automatically.

## API Endpoints

The dashboard provides the following API endpoints:

| Method | Endpoint | Description |
|---|---|---|
| GET | `/api/stream` | Sends live dashboard updates using SSE. |
| GET | `/api/state` | Returns the current system status. |
| GET | `/api/history?range=1h\|24h` | Returns data for the history chart. |
| GET | `/api/incidents` | Returns the warning and danger history. |
| GET/PUT | `/api/settings` | Gets or updates `{warn, danger, maxLoad}` settings. |
| POST | `/api/servo` | Controls the servo using `{action:"open"\|"close"}` and/or `{auto:true\|false}`. |
| POST | `/api/simulate` | Changes the simulation scenario using `{scenario:"normal"\|"warn"\|"danger"}`. |
| POST | `/api/telemetry` | Receives sensor data from the ESP32. |

## Connecting the ESP32

The ESP32 sends sensor data to the server periodically. It also receives the latest servo command from the server response.

Here is an example of sending sensor data using `curl`:

```bash
curl -X POST http://SERVER_IP:3000/api/telemetry \
  -H 'Content-Type: application/json' \
  -d '{"pitch":4.0,"roll":3.0,"load":1.2,"rssi":-52}'
```

Example server response:

```json
{
  "ok": true,
  "status": "safe",
  "alarm": false,
  "led": {
    "color": "green",
    "rgb": [0, 255, 0]
  },
  "servo": {
    "command": "open",
    "angle": 30
  }
}
```

### RGB LED and Buzzer

The RGB LED follows the current system status:

- **Green** — Safe
- **Yellow** — Warning
- **Red** — Danger

The buzzer also turns on when the system detects a Danger condition.

The ESP32 can use the `led.rgb` values from the server response to control the red, green, and blue LED pins.

### Server Connection Timeout

If the server does not receive sensor data for more than 10 seconds, it automatically switches back to the built-in sensor simulator.

## Additional Notes

- Sensor history and incident records are stored in memory. This means the data will be cleared when the server restarts.
- Only threshold settings are saved to a file (`data/settings.json`).
- The system uses **HTTP and SSE** for communication, not MQTT.
- If you want to use HTTPS, you can place the server behind a reverse proxy such as Nginx or Caddy.
