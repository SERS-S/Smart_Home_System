package webserver

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"testing/fstest"
	"time"
)

func TestAutomationAPI(t *testing.T) {
	s := New(fstest.MapFS{}, time.Second)
	s.SetCommands(Commands{SetAutomation: s.SetAutomation})
	for _, body := range []string{`{}`, `{"lux":-1,"closed_percent":50}`, `{"lux":1,"closed_percent":101}`, `{"lux":1,"closed_percent":null}`, `{"lux":1,"closed_percent":50} {}`} {
		w := httptest.NewRecorder()
		s.Handler().ServeHTTP(w, httptest.NewRequest(http.MethodPost, "/api/automation", strings.NewReader(body)))
		if w.Code != http.StatusBadRequest {
			t.Fatalf("%s: %d", body, w.Code)
		}
	}
	w := httptest.NewRecorder()
	s.Handler().ServeHTTP(w, httptest.NewRequest(http.MethodPost, "/api/automation", strings.NewReader(`{"lux":0,"closed_percent":100}`)))
	if w.Code != http.StatusOK || s.Snapshot().Automation == nil || s.Snapshot().Automation.ClosedPercent != 100 {
		t.Fatalf("set failed: %d %s", w.Code, w.Body.String())
	}
	w = httptest.NewRecorder()
	s.Handler().ServeHTTP(w, httptest.NewRequest(http.MethodDelete, "/api/automation", nil))
	if w.Code != http.StatusNoContent || s.Snapshot().Automation != nil {
		t.Fatal("delete failed")
	}
	if New(fstest.MapFS{}, time.Second).Snapshot().Automation != nil {
		t.Fatal("rule survived server restart")
	}
}
