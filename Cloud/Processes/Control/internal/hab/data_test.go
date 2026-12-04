package hab

import (
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"testing"

	"smart-home/control/internal/command"
	"smart-home/control/internal/config"
	"smart-home/control/internal/device"
)

type capturePublisher struct{ messages []command.Publication }

func (p *capturePublisher) Ready() bool { return true }
func (p *capturePublisher) Enqueue(v command.Publication) error {
	p.messages = append(p.messages, v)
	return nil
}

func TestMeasurementsPublishOnlyNewPackets(t *testing.T) {
	c := config.Config{LightID: "light", TemperatureID: "temperature", HistoryPoints: 10, QueueSize: 10, Topics: config.Topics{Light: "telemetry/home/light", Temperature: "telemetry/home/temperature", Hab: "hab/home"}}
	pub := &capturePublisher{}
	d := New(c, pub, nil, slog.New(slog.NewTextHandler(io.Discard, nil)))
	light := device.Message{Topic: c.Topics.Light + "/data", Payload: []byte(`{"device_id":"light","illuminance":23,"unit":"lux","serial":1,"timestamp":"2026-12-04T10:00:00Z"}`)}
	historical := light
	historical.Historical = true
	if err := d.apply(context.Background(), historical); err != nil {
		t.Fatal(err)
	}
	if len(pub.messages) != 0 {
		t.Fatal("history published as a new packet")
	}
	for i := 0; i < 2; i++ {
		if err := d.apply(context.Background(), light); err != nil {
			t.Fatal(err)
		}
	}
	temp := device.Message{Topic: c.Topics.Temperature + "/data", Payload: []byte(`{"device_id":"temperature","temperature":21,"unit":"celsius","serial":2,"timestamp":"2026-12-04T10:00:00Z"}`)}
	if err := d.apply(context.Background(), temp); err != nil {
		t.Fatal(err)
	}
	if len(pub.messages) != 3 {
		t.Fatalf("got %d publications", len(pub.messages))
	}
	if pub.messages[0].Topic != "hab/home/data/light" || pub.messages[2].Topic != "hab/home/data/temperature" {
		t.Fatal("wrong topic")
	}
	var body struct {
		Now  float64 `json:"now_lux"`
		List []Point `json:"list_lux"`
	}
	if err := json.Unmarshal(pub.messages[1].Payload, &body); err != nil || body.Now != 23 || len(body.List) != 3 {
		t.Fatalf("wrong payload: %+v %v", body, err)
	}
}
