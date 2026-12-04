// Package api keeps the most recent weather message from the API service.
package api

import (
	"context"
	"encoding/json"
	"log/slog"
	"time"
	"unicode/utf8"

	"smart-home/control/internal/device"
)

const WeatherTopic = "api/home/weather"
const maxPayloadSize = 8192

type Weather struct {
	ReceivedAt time.Time       `json:"received_at"`
	Retained   bool            `json:"retained"`
	Data       json.RawMessage `json:"data"`
}

type State struct {
	Weather *Weather `json:"weather"`
}

func (s State) Copy() State {
	if s.Weather != nil {
		weather := *s.Weather
		weather.Data = append(json.RawMessage(nil), s.Weather.Data...)
		s.Weather = &weather
	}
	return s
}

type Receiver struct {
	onChange func(State)
	logger   *slog.Logger
}

func New(onChange func(State), logger *slog.Logger) *Receiver {
	return &Receiver{onChange: onChange, logger: logger}
}

func (r *Receiver) Deliver(ctx context.Context, message device.Message) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	var object map[string]json.RawMessage
	if message.Topic != WeatherTopic || len(message.Payload) > maxPayloadSize || !utf8.Valid(message.Payload) || json.Unmarshal(message.Payload, &object) != nil || object == nil {
		if r.logger != nil {
			r.logger.Warn("Ignoring invalid API weather message")
		}
		return nil
	}
	if r.onChange != nil {
		r.onChange(State{Weather: &Weather{ReceivedAt: time.Now().UTC(), Retained: message.Retained, Data: append(json.RawMessage(nil), message.Payload...)}})
	}
	return nil
}
