package main

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"time"

	"smart-home/control/internal/config"
	"smart-home/control/internal/device"
	"smart-home/control/internal/hab"
	"smart-home/control/internal/light"
	"smart-home/control/internal/temperature"
)

type telemetryRow struct {
	ID        string  `json:"id"`
	DeviceID  string  `json:"device_id"`
	Value     float64 `json:"value"`
	Type      string  `json:"type"`
	Unit      string  `json:"unit"`
	Serial    uint64  `json:"serial"`
	Timestamp int64   `json:"timestamp"`
}

func fetchMeasurements(ctx context.Context) ([]telemetryRow, error) {
	conn, err := (&net.Dialer{Timeout: 2 * time.Second}).DialContext(ctx, "unix", "/run/smart-home/telemetry.sock")
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	if err = conn.SetDeadline(time.Now().Add(2 * time.Second)); err != nil {
		return nil, err
	}
	if _, err = fmt.Fprintln(conn, "measurements"); err != nil {
		return nil, err
	}
	var rows []telemetryRow
	if err = json.NewDecoder(bufio.NewReader(conn)).Decode(&rows); err != nil {
		return nil, err
	}
	return rows, nil
}
func pollMeasurements(ctx context.Context, c config.Config, lightDevice *light.Device, tempDevice *temperature.Device, hub *hab.Device, logger *slog.Logger) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	seen := map[string]bool{}
	first := true
	failed := false
	for {
		rows, err := fetchMeasurements(ctx)
		if err != nil {
			if !failed && ctx.Err() == nil {
				logger.Warn("Telemetry measurements unavailable", "error", err)
			}
			failed = true
		} else {
			failed = false
			if first {
				counts := map[string]int{}
				for i := len(rows) - 1; i >= 0; i-- {
					r := rows[i]
					if r.DeviceID == c.LightID && r.Type == "illuminance" || r.DeviceID == c.TemperatureID && r.Type == "temperature" {
						counts[r.Type]++
						if counts[r.Type] > c.HistoryPoints {
							seen[r.ID] = true
						}
					}
				}
				first = false
			}
			current := make(map[string]bool, len(rows))
			for _, r := range rows {
				current[r.ID] = true
				if seen[r.ID] {
					continue
				}
				var topic, field string
				var target interface {
					Deliver(context.Context, device.Message) error
				}
				switch {
				case r.DeviceID == c.LightID && r.Type == "illuminance":
					topic = c.Topics.Light + "/data"
					field = "illuminance"
					target = lightDevice
				case r.DeviceID == c.TemperatureID && r.Type == "temperature":
					topic = c.Topics.Temperature + "/data"
					field = "temperature"
					target = tempDevice
				default:
					continue
				}
				payload, e := json.Marshal(map[string]any{"device_id": r.DeviceID, field: r.Value, "unit": r.Unit, "serial": r.Serial, "timestamp": time.Unix(r.Timestamp, 0).UTC().Format(time.RFC3339)})
				if e != nil {
					continue
				}
				message := device.Message{Topic: topic, Payload: payload}
				if e = target.Deliver(ctx, message); e != nil {
					break
				}
				if e = hub.Deliver(ctx, message); e != nil {
					break
				}
				seen[r.ID] = true
			}
			for id := range seen {
				if !current[id] {
					delete(seen, id)
				}
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
	}
}
