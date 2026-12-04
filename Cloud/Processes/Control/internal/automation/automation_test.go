package automation

import (
	"context"
	"testing"
	"time"

	"smart-home/control/internal/device"
	"smart-home/control/internal/webserver"
)

func TestRuleTriggersOnceAndRearms(t *testing.T) {
	now := time.Now()
	lux := 600.0
	level := 100
	s := webserver.State{MQTTConnected: true}
	s.Light.ConnectionKnown, s.Light.Connected, s.Light.Illuminance, s.Light.Timestamp = true, true, &lux, &now
	s.Motor.ConnectionKnown, s.Motor.Connected, s.Motor.Level = true, true, &level
	calls := 0
	target := -1
	c := New(func() webserver.State { return s }, func(*Rule) {}, func(_ context.Context, n int) (device.Result, error) {
		calls++
		target = n
		return device.Result{}, nil
	})
	c.evaluate(context.Background())
	if calls != 0 {
		t.Fatal("unconfigured rule fired")
	}
	c.Set(&Rule{Lux: 500, ClosedPercent: 70})
	c.evaluate(context.Background())
	c.evaluate(context.Background())
	if calls != 1 || target != 30 {
		t.Fatalf("calls=%d target=%d", calls, target)
	}
	lux = 400
	c.evaluate(context.Background())
	lux = 500
	c.evaluate(context.Background())
	if calls != 2 {
		t.Fatalf("rule did not rearm: %d", calls)
	}
	c.Set(nil)
	c.evaluate(context.Background())
	if calls != 2 {
		t.Fatal("disabled rule fired")
	}
}

func TestRuleRequiresOnlineFreshDevices(t *testing.T) {
	now := time.Now()
	lux := 500.0
	level := 100
	s := webserver.State{MQTTConnected: true}
	s.Light.ConnectionKnown, s.Light.Connected, s.Light.Illuminance, s.Light.Timestamp = true, true, &lux, &now
	s.Motor.ConnectionKnown, s.Motor.Connected, s.Motor.Level = true, true, &level
	calls := 0
	c := New(func() webserver.State { return s }, func(*Rule) {}, func(context.Context, int) (device.Result, error) { calls++; return device.Result{}, nil })
	c.Set(&Rule{Lux: 100, ClosedPercent: 50})
	s.Light.Connected = false
	c.evaluate(context.Background())
	s.Light.Connected = true
	s.Motor.Connected = false
	c.evaluate(context.Background())
	s.Motor.Connected = true
	s.MQTTConnected = false
	c.evaluate(context.Background())
	s.MQTTConnected = true
	old := now.Add(-time.Hour)
	s.Light.Timestamp = &old
	c.evaluate(context.Background())
	s.Light.Timestamp = &now
	if calls != 0 {
		t.Fatal("acted on unavailable or stale data")
	}
	c.evaluate(context.Background())
	if calls != 1 {
		t.Fatal("failed to act on fresh data")
	}
}
