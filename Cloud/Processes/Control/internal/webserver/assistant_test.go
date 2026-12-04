package webserver

import (
	"context"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"testing/fstest"
	"time"
)

func TestAssistantText(t *testing.T) {
	s := New(fstest.MapFS{}, time.Second)
	var received string
	s.SetCommands(Commands{AssistantText: func(_ context.Context, text string) (string, error) { received = text; return "ответ", nil }})
	for _, tc := range []struct {
		body   string
		status int
	}{{`{"text":"Привет"}`, http.StatusOK}, {`{"text":" "}`, http.StatusBadRequest}, {`{"text":"x","extra":1}`, http.StatusBadRequest}} {
		w := httptest.NewRecorder()
		r := httptest.NewRequest("POST", "/api/assistant", strings.NewReader(tc.body))
		s.Handler().ServeHTTP(w, r)
		if w.Code != tc.status {
			t.Fatalf("body %s: got %d", tc.body, w.Code)
		}
	}
	if received != "Привет" {
		t.Fatalf("received %q", received)
	}
}
