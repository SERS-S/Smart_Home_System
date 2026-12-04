package prompt

import (
	"encoding/json"
	"strings"
	"testing"
	"time"

	"smart-home/ai-assistant/internal/protocol"
)

func TestWeatherInRequestContext(t *testing.T) {
	r := protocol.Request{RequestID: "00000000-0000-4000-8000-000000000001", SessionID: "hab_01", Source: "voice", Text: "Ассистент, какая погода?", Timestamp: time.Now(), API: protocol.API{Weather: &protocol.Weather{ReceivedAt: time.Now(), Retained: true, Data: json.RawMessage(`{"humidity":70,"wind":{"speed":3.5}}`)}}}
	encoded, err := json.Marshal(r)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := protocol.Decode(encoded, 100)
	if err != nil {
		t.Fatal(err)
	}
	messages := Messages(decoded)
	if !strings.Contains(messages[1].Content, `"humidity":70`) || !strings.Contains(messages[1].Content, `"retained":true`) || !strings.Contains(messages[1].Content, `"speed":3.5`) {
		t.Fatalf("weather missing from prompt: %s", messages[1].Content)
	}
	decoded.API.Weather = nil
	if !strings.Contains(Messages(decoded)[1].Content, `"weather":null`) {
		t.Fatal("missing data must be explicit")
	}
}
