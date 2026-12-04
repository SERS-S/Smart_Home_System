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
	Sequence  int64   `json:"seq"`
	ID        string  `json:"id"`
	DeviceID  string  `json:"device_id"`
	Value     float64 `json:"value"`
	Type      string  `json:"type"`
	Unit      string  `json:"unit"`
	Serial    uint64  `json:"serial"`
	Timestamp int64   `json:"timestamp"`
}

func fetchMeasurements(ctx context.Context, cursor *int64) ([]telemetryRow, error) {
	conn, err := (&net.Dialer{Timeout: 2 * time.Second}).DialContext(ctx, "unix", "/run/smart-home/telemetry.sock")
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	if err = conn.SetDeadline(time.Now().Add(2 * time.Second)); err != nil {
		return nil, err
	}
	request := "measurements"
	if cursor != nil {
		request = fmt.Sprintf("measurements_since %d", *cursor)
	}
	if _, err = fmt.Fprintln(conn, request); err != nil {
		return nil, err
	}
	var rows []telemetryRow
	if err = json.NewDecoder(bufio.NewReader(conn)).Decode(&rows); err != nil {
		return nil, err
	}
	return rows, nil
}
func pollMeasurements(ctx context.Context, c config.Config, lightDevice *light.Device, tempDevice *temperature.Device, hub *hab.Device, logger *slog.Logger) {
	ticker := time.NewTicker(200 * time.Millisecond)
	defer ticker.Stop()
	var cursor int64
	first, failed := true, false
	for {
		var after *int64
		if !first {
			after = &cursor
		}
		rows, err := fetchMeasurements(ctx, after)
		if err != nil {
			if !failed && ctx.Err() == nil {
				logger.Warn("Telemetry measurements unavailable", "error", err)
			}
			failed = true
		} else {
			failed = false
			// Restore only the configured amount of history for each device.
			counts := map[string]int{}
			keep := make(map[int]bool)
			if first {
				for i := len(rows) - 1; i >= 0; i-- {
					r := rows[i]
					if (r.DeviceID == c.LightID && r.Type == "illuminance") || (r.DeviceID == c.TemperatureID && r.Type == "temperature") {
						counts[r.Type]++
						if counts[r.Type] <= c.HistoryPoints {
							keep[i] = true
						}
					}
				}
			}
			for i, r := range rows {
				if first && !keep[i] {
					cursor = r.Sequence
					continue
				}
				if err := deliverMeasurement(ctx, c, r, first, lightDevice, tempDevice, hub); err != nil {
					break
				}
				cursor = r.Sequence
			}
			if ctx.Err() != nil {
				return
			}
			first = false
			// Drain a full page immediately instead of waiting for the next tick.
			if len(rows) == 1000 {
				continue
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
	}
}

type measurementReceiver interface {
	Deliver(context.Context, device.Message) error
}

func deliverMeasurement(ctx context.Context, c config.Config, r telemetryRow, historical bool, lightDevice, tempDevice, hub measurementReceiver) error {
	var topic, field string
	var target measurementReceiver
	switch {
	case r.DeviceID == c.LightID && r.Type == "illuminance":
		topic, field, target = c.Topics.Light+"/data", "illuminance", lightDevice
	case r.DeviceID == c.TemperatureID && r.Type == "temperature":
		topic, field, target = c.Topics.Temperature+"/data", "temperature", tempDevice
	default:
		return nil
	}
	payload, err := json.Marshal(map[string]any{"device_id": r.DeviceID, field: r.Value, "unit": r.Unit, "serial": r.Serial, "timestamp": time.Unix(r.Timestamp, 0).UTC().Format(time.RFC3339)})
	if err != nil {
		return err
	}
	message := device.Message{Topic: topic, Payload: payload, Historical: historical}
	if err = target.Deliver(ctx, message); err != nil {
		return err
	}
	return hub.Deliver(ctx, message)
}
