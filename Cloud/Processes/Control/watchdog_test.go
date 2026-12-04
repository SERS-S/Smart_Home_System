package main

import (
	"context"
	"errors"
	"io"
	"log/slog"
	"sync/atomic"
	"testing"
	"testing/synctest"
	"time"

	"smart-home/control/internal/command"
	"smart-home/control/internal/config"
	"smart-home/control/internal/device"
	"smart-home/control/internal/hab"
	"smart-home/control/internal/light"
	"smart-home/control/internal/motor"
	"smart-home/control/internal/mqtt"
	"smart-home/control/internal/temperature"
)

type watchdogPublisher struct{}

func (watchdogPublisher) Ready() bool                       { return true }
func (watchdogPublisher) Enqueue(command.Publication) error { return nil }

// Run all four real device loops with virtual time, using the same routing
// fan-out as Control. Test the production timeout, not a shortened substitute.
func TestDeviceInfoDeadlines(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		cfg := config.Config{
			QueueSize: 16, HistoryPoints: 4,
			LightID: "light", TemperatureID: "temperature", MotorID: "motor", HabID: "hab",
			Topics:     config.Topics{Light: "light", Temperature: "temperature", Motor: "motor", Hab: "hab"},
			MotorRetry: config.Retry{Interval: 10 * time.Minute, Attempts: 2},
			HabRetry:   config.Retry{Interval: 10 * time.Minute, Attempts: 2},
		}
		logger := slog.New(slog.NewTextHandler(io.Discard, nil))
		var ls light.State
		var ts temperature.State
		var ms motor.State
		var hs hab.State
		var lightSnapshot atomic.Pointer[light.State]
		var temperatureSnapshot atomic.Pointer[temperature.State]
		var motorSnapshot atomic.Pointer[motor.State]
		var habSnapshot atomic.Pointer[hab.State]
		ld := light.New(cfg, func(s light.State, _ []string) { lightSnapshot.Store(&s) }, logger)
		td := temperature.New(cfg, func(s temperature.State, _ []string) { temperatureSnapshot.Store(&s) }, logger)
		md := motor.New(cfg, watchdogPublisher{}, func(s motor.State, _ []string) { motorSnapshot.Store(&s) }, logger)
		hd := hab.New(cfg, watchdogPublisher{}, func(s hab.State, _ []string) { habSnapshot.Store(&s) }, logger)
		settle := func() {
			synctest.Wait()
			ls, ts, ms, hs = *lightSnapshot.Load(), *temperatureSnapshot.Load(), *motorSnapshot.Load(), *habSnapshot.Load()
		}
		go ld.Run(ctx)
		go td.Run(ctx)
		go md.Run(ctx)
		go hd.Run(ctx)
		settle()

		send := func(r mqtt.Receiver, topic, payload string, retained bool) {
			t.Helper()
			if err := r.Deliver(ctx, device.Message{Topic: topic, Payload: []byte(payload), Retained: retained}); err != nil {
				t.Fatal(err)
			}
			settle()
		}
		status := func(s device.Common, connected, known bool) {
			t.Helper()
			if s.Connected != connected || s.ConnectionKnown != known {
				t.Fatalf("%s: connected=%t known=%t; want %t/%t", s.DeviceID, s.Connected, s.ConnectionKnown, connected, known)
			}
		}
		for _, s := range []device.Common{ls.Common, ts.Common, ms.Common, hs.Common} {
			status(s, false, false)
		}
		send(ld, "light/info", `{"device_id":"light"}`, false)
		send(md, "motor/info", `{"device_id":"motor","state":"down","level":37}`, false)
		if ms.Level == nil || *ms.Level != 37 {
			t.Fatal("motor info lost intermediate level")
		}
		send(hd, "hab/signal", `{"device_id":"hab","signal":"connect"}`, false)
		send(hd, "hab/info", `{"device_id":"hab","version":"0.1"}`, false)
		if _, err := md.UpTo(ctx, 55); err != nil {
			t.Fatal(err)
		}
		settle()
		if hs.Operation == nil || hs.Operation.Status != "pending" {
			t.Fatal("initial HAB connect did not start voice")
		}
		time.Sleep(time.Minute)
		send(ld, "light/info", `{"device_id":"light"}`, false)
		time.Sleep(59 * time.Second)
		send(mqtt.Receivers{td, hd}, "temperature/data", `{"device_id":"temperature","temperature":21,"unit":"celsius","serial":1,"timestamp":"2026-01-01T00:00:00Z"}`, false)
		send(md, "motor/info", `{"device_id":"light"}`, false)
		send(md, "motor/info", `{"device_id":"motor","level":101}`, false)
		send(hd, "hab/info", `{"device_id":"hab"}`, true)
		status(ls.Common, true, true)
		status(ts.Common, false, false)
		status(ms.Common, true, true)
		status(hs.Common, true, true)
		time.Sleep(time.Second)
		settle()
		status(ls.Common, true, true)
		status(ts.Common, false, true)
		status(ms.Common, false, true)
		status(hs.Common, false, true)
		if ms.Operation == nil || ms.Operation.Status != "cancelled" || hs.Operation.Status != "cancelled" {
			t.Fatal("timeout did not cancel pending operations")
		}
		if hs.Recording != nil || hs.RequestedRecording != nil {
			t.Fatal("timeout did not clear HAB recording state")
		}
		if _, err := md.Up(ctx); !errors.Is(err, device.ErrDisconnected) {
			t.Fatalf("offline motor accepted command: %v", err)
		}
		hd.Broker(ctx, false)
		settle()
		status(hs.Common, false, true)
		hd.Broker(ctx, true)
		settle()
		send(hd, "hab/signal", `{"signal":"connect"}`, false)
		status(hs.Common, false, true)
		if hs.Operation.Status != "cancelled" {
			t.Fatal("connect signal started voice without fresh info")
		}
		send(hd, "hab/info", `{"device_id":"hab"}`, false)
		status(hs.Common, true, true)
		if hs.Operation.Status != "pending" || hs.RequestedRecording == nil || !*hs.RequestedRecording {
			t.Fatal("HAB did not resume connect handling on fresh info")
		}
		send(md, "motor/info", `{"device_id":"motor","level":37}`, false)
		send(td, "temperature/info", `{"device_id":"temperature"}`, false)
		status(ms.Common, true, true)
		status(ts.Common, true, true)
		time.Sleep(59 * time.Second)
		send(mqtt.Receivers{ld, hd}, "light/data", `{"device_id":"light","illuminance":100,"unit":"lux","serial":1,"timestamp":"2026-01-01T00:00:00Z"}`, false)
		status(ls.Common, true, true)
		time.Sleep(time.Second)
		settle()
		status(ls.Common, false, true)
		status(ms.Common, true, true)
		status(ts.Common, true, true)
		status(hs.Common, true, true)
		send(ld, "light/info", `{"device_id":"light"}`, false)
		status(ls.Common, true, true)
		send(hd, "hab/signal", `{"signal":"disconnect"}`, false)
		status(hs.Common, false, true)
		time.Sleep(time.Minute)
		settle()
		status(hs.Common, false, true)
		// Reconnect can deliver info before signal; that signal must still
		// trigger voice once, while info alone must not start recording.
		send(hd, "hab/info", `{"device_id":"hab"}`, false)
		status(hs.Common, true, true)
		if hs.Operation.Status != "cancelled" {
			t.Fatal("info alone restarted voice")
		}
		send(hd, "hab/signal", `{"signal":"connect"}`, false)
		if hs.Operation.Status != "pending" {
			t.Fatal("connect after info did not start voice")
		}
		operation := hs.Operation.ID
		send(hd, "hab/signal", `{"signal":"connect"}`, false)
		if hs.Operation.ID != operation {
			t.Fatal("duplicate connect restarted voice")
		}
	})
}
