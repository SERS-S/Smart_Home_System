// Package automation evaluates the current light reading against an in-memory rule.
package automation

import (
	"context"
	"sync"
	"time"

	"smart-home/control/internal/device"
	"smart-home/control/internal/webserver"
)

type Rule = webserver.AutomationRule

type Controller struct {
	mu       sync.Mutex
	rule     *Rule
	fired    bool
	snapshot func() webserver.State
	publish  func(*Rule)
	down     func(context.Context, int) (device.Result, error)
	wake     chan struct{}
}

func New(snapshot func() webserver.State, publish func(*Rule), down func(context.Context, int) (device.Result, error)) *Controller {
	return &Controller{snapshot: snapshot, publish: publish, down: down, wake: make(chan struct{}, 1)}
}

func (c *Controller) Set(rule *Rule) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if rule == nil {
		c.rule = nil
	} else {
		copy := *rule
		c.rule = &copy
	}
	c.fired = false
	c.publish(c.rule)
	select {
	case c.wake <- struct{}{}:
	default:
	}
}

func (c *Controller) Run(ctx context.Context) {
	timer := time.NewTicker(time.Second)
	defer timer.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-c.wake:
		case <-timer.C:
		}
		c.evaluate(ctx)
	}
}

func (c *Controller) evaluate(ctx context.Context) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.rule == nil {
		return
	}
	s := c.snapshot()
	if !s.MQTTConnected || !s.Light.ConnectionKnown || !s.Light.Connected || s.Light.Illuminance == nil || s.Light.Timestamp == nil {
		return
	}
	// Telemetry can return historical data after a restart; never act on stale readings.
	age := time.Since(*s.Light.Timestamp)
	if age < -time.Minute || age > 15*time.Minute {
		return
	}
	if *s.Light.Illuminance < c.rule.Lux {
		c.fired = false
		return
	}
	if c.fired || !s.Motor.ConnectionKnown || !s.Motor.Connected || s.Motor.Level == nil || (s.Motor.Operation != nil && s.Motor.Operation.Status == "pending") {
		return
	}
	target := 100 - c.rule.ClosedPercent
	if *s.Motor.Level <= target {
		c.fired = true
		return
	}
	callCtx, cancel := context.WithTimeout(ctx, 3*time.Second)
	defer cancel()
	if _, err := c.down(callCtx, target); err == nil {
		c.fired = true
	}
}
