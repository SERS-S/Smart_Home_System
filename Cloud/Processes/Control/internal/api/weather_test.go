package api

import (
	"context"
	"encoding/json"
	"strings"
	"testing"

	"smart-home/control/internal/device"
)

func TestLatestWeatherAndInvalidMessages(t *testing.T) {
	var state State
	receiver := New(func(s State) { state = s.Copy() }, nil)
	original := []byte(`{"humidity":75,"wind":{"speed":2.5},"sun":{"sunrise":"2026-12-04T06:00Z"}}`)
	if err := receiver.Deliver(context.Background(), device.Message{Topic: WeatherTopic, Payload: original, Retained: true}); err != nil {
		t.Fatal(err)
	}
	original[0] = 'x'
	if state.Weather == nil || !state.Weather.Retained || state.Weather.ReceivedAt.IsZero() || !json.Valid(state.Weather.Data) {
		t.Fatalf("invalid state: %+v", state)
	}
	previous := string(state.Weather.Data)
	for _, raw := range []string{`null`, `[]`, `{`, strings.Repeat(" ", maxPayloadSize+1)} {
		_ = receiver.Deliver(context.Background(), device.Message{Topic: WeatherTopic, Payload: []byte(raw)})
		if string(state.Weather.Data) != previous {
			t.Fatalf("accepted invalid message %q", raw)
		}
	}
	_ = receiver.Deliver(context.Background(), device.Message{Topic: WeatherTopic, Payload: []byte(`{"humidity":48}`)})
	if state.Weather.Retained || string(state.Weather.Data) != `{"humidity":48}` {
		t.Fatalf("latest message missing: %+v", state.Weather)
	}
}
