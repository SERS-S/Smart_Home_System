package assistant

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"smart-home/ai-assistant/internal/config"
	"smart-home/ai-assistant/internal/protocol"
)

type fakeAgent struct{}

func (fakeAgent) Ready() bool { return true }
func (fakeAgent) Complete(context.Context, protocol.Request) (string, error) {
	return "Проверка ответа", nil
}
func TestSocketReturnsAnswerAndPrints(t *testing.T) {
	root, err := os.MkdirTemp("/tmp", "shs-ai-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(root) })
	c := config.Config{Root: root, SocketPath: filepath.Join(root, "a.sock"), QueueSize: 4, MaxConnections: 2, MaxFrameBytes: 8192, MaxTextRunes: 100, AgentTimeout: 3 * time.Second, SensorMaxAge: time.Minute, RatePerMinute: 600, CacheEntries: 8, CacheTTL: time.Hour}
	var output bytes.Buffer
	s, err := New(c, fakeAgent{}, &output, slog.New(slog.NewTextHandler(io.Discard, nil)))
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go s.Worker(ctx)
	go s.Serve(ctx)
	var conn net.Conn
	for i := 0; i < 100; i++ {
		conn, err = net.DialTimeout("unix", c.SocketPath, time.Second)
		if err == nil {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
	req := protocol.Request{RequestID: "00000000-0000-4000-8000-000000000001", SessionID: "hab_01", Source: "voice", Text: "Ассистент, привет", Timestamp: time.Now(), ExpectReply: true}
	if err = json.NewEncoder(conn).Encode(req); err != nil {
		t.Fatal(err)
	}
	var response result
	if err = json.NewDecoder(bufio.NewReader(conn)).Decode(&response); err != nil {
		t.Fatal(err)
	}
	if response.Answer != "Проверка ответа" || response.Error != "" {
		t.Fatalf("response: %+v", response)
	}
	if output.String() != "Проверка ответа\n" {
		t.Fatalf("output: %q", output.String())
	}
}
