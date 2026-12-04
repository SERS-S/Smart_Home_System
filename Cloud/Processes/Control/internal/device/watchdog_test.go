package device

import (
	"testing"
	"time"
)

func TestInfoWatchdog(t *testing.T) {
	var w InfoWatchdog
	w.Start()
	defer w.Stop()
	c := Common{DeviceID: "test"}
	info, err := ParseInfo([]byte(`{"device_id":"test","version":"1"}`), c.DeviceID)
	if err != nil {
		t.Fatal(err)
	}
	w.Refresh(&c, info)
	if !c.Connected || !c.ConnectionKnown {
		t.Fatal("info did not establish connection")
	}
	// Use a short deadline to exercise the actual timer without a two-minute test.
	w.timer.Reset(10 * time.Millisecond)
	c.Touch() // Data and feedback update last_seen, not the info deadline.
	select {
	case <-w.Timer():
		w.Expire(&c)
	case <-time.After(time.Second):
		t.Fatal("watchdog did not expire")
	}
	if c.Connected || !c.ConnectionKnown {
		t.Fatal("timeout did not mark device disconnected")
	}
	if connected, err := w.Signal(&c, []byte(`{"signal":"connect"}`)); err != nil || connected || c.Connected {
		t.Fatal("signal revived an expired device")
	}
	w.Refresh(&c, info)
	if !c.Connected || !c.ConnectionKnown {
		t.Fatal("fresh info did not recover device")
	}
	if _, err := w.Signal(&c, []byte(`{"signal":"disconnect"}`)); err != nil || c.Connected {
		t.Fatal("explicit disconnect did not take effect")
	}
}
