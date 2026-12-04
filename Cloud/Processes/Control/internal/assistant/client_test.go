package assistant

import (
	"bufio"
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"smart-home/control/internal/api"
	"smart-home/control/internal/config"
	"smart-home/control/internal/webserver"
)

func TestWeatherForwardedForVoiceAndText(t *testing.T) {
	root, err := os.MkdirTemp("/tmp", "assistant-api-")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(root)
	path := filepath.Join(root, "a.sock")
	listener, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	frames := make(chan request, 2)
	errors := make(chan error, 1)
	go func() {
		for i := 0; i < 2; i++ {
			conn, err := listener.Accept()
			if err != nil {
				errors <- err
				return
			}
			var frame request
			if err = json.NewDecoder(bufio.NewReader(conn)).Decode(&frame); err != nil {
				conn.Close()
				errors <- err
				return
			}
			frames <- frame
			if frame.ExpectReply {
				_, _ = conn.Write([]byte("{\"answer\":\"ok\"}\n"))
			}
			conn.Close()
		}
	}()
	c := config.Config{AssistantEnabled: true, AssistantSocketPath: path, AssistantWriteTimeout: time.Second, QueueSize: 4, HabID: "hab_01"}
	state := webserver.State{API: api.State{Weather: &api.Weather{ReceivedAt: time.Now(), Retained: true, Data: json.RawMessage(`{"humidity":70,"sun":{"sunrise":"06:00"}}`)}}}
	client := New(c, func() webserver.State { return state })
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	if err = client.Forward(ctx, "Ассистент, погода"); err != nil {
		t.Fatal(err)
	}
	if _, err = client.SendText(ctx, "Погода"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		select {
		case frame := <-frames:
			if frame.API.Weather == nil || string(frame.API.Weather.Data) != string(state.API.Weather.Data) || !frame.API.Weather.Retained {
				t.Fatalf("weather missing: %+v", frame.API)
			}
		case err := <-errors:
			t.Fatal(err)
		case <-ctx.Done():
			t.Fatal(ctx.Err())
		}
	}
}
