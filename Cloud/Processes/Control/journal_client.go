package main

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"smart-home/control/internal/webserver"
	"time"
)

func fetchJournal(ctx context.Context) ([]webserver.JournalEntry, error) {
	conn, err := (&net.Dialer{Timeout: 2 * time.Second}).DialContext(ctx, "unix", "/run/smart-home/telemetry.sock")
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	if err = conn.SetDeadline(time.Now().Add(2 * time.Second)); err != nil {
		return nil, err
	}
	if _, err = fmt.Fprintln(conn, "journal"); err != nil {
		return nil, err
	}
	var rows []struct {
		ID        string `json:"id"`
		Text      string `json:"text"`
		Timestamp int64  `json:"timestamp"`
	}
	decoder := json.NewDecoder(bufio.NewReader(conn))
	if err = decoder.Decode(&rows); err != nil {
		return nil, err
	}
	if len(rows) > 40 {
		return nil, fmt.Errorf("too many journal entries")
	}
	entries := make([]webserver.JournalEntry, 0, len(rows))
	for _, row := range rows {
		entries = append(entries, webserver.JournalEntry{ID: row.ID, Text: row.Text, Timestamp: time.Unix(row.Timestamp, 0).UTC()})
	}
	return entries, nil
}
func pollJournal(ctx context.Context, web *webserver.WebServer, logger *slog.Logger) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	failed := false
	for {
		entries, err := fetchJournal(ctx)
		if err != nil {
			if !failed && ctx.Err() == nil {
				logger.Warn("Telemetry journal unavailable", "error", err)
			}
			failed = true
		} else {
			failed = false
			web.OnJournalChanged(entries)
		}
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
	}
}
