package motor

import (
	"context"
	"io"
	"log/slog"
	"smart-home/control/internal/config"
	"smart-home/control/internal/device"
	"testing"
	"time"
)

func TestFeedbackCompletion(t *testing.T) {
	for _, tc := range []struct {
		name, payload, status string
		level, invalid        bool
	}{
		{"success", `{"operation_id":4503599627370497,"completed":true}`, "confirmed", true, false},
		{"failure", `{"operation_id":4503599627370497,"completed":false}`, "failed", false, false},
		{"missing", `{"operation_id":4503599627370497}`, "pending", false, true},
		{"legacy", `{"operation_id":4503599627370497,"state":"up"}`, "pending", false, true},
		{"wrong type", `{"operation_id":4503599627370497,"completed":"true"}`, "pending", false, true},
		{"other", `{"operation_id":4,"completed":true}`, "pending", false, false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cfg := config.Config{Topics: config.Topics{Motor: "motor/home"}}
			d := New(cfg, nil, nil, slog.New(slog.NewTextHandler(io.Discard, nil)))
			d.tracker.Observe(context.Background(), 4503599627370497, "up", time.Minute)
			defer d.tracker.Cancel()
			target := 35
			d.state.TargetLevel = &target
			err := d.apply(context.Background(), device.Message{Topic: "motor/home/command/feedback", Payload: []byte(tc.payload)})
			if (err != nil) != tc.invalid {
				t.Fatalf("error: %v", err)
			}
			if got := d.tracker.Snapshot().Status; got != tc.status {
				t.Fatalf("status=%s", got)
			}
			if (d.state.Level != nil) != tc.level {
				t.Fatalf("level=%v", d.state.Level)
			}
		})
	}
}
