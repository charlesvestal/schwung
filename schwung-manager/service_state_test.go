package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestServiceRecordsRoundTrip(t *testing.T) {
	base := t.TempDir()
	recs, err := loadServiceRecords(base)
	if err != nil || len(recs) != 0 {
		t.Fatalf("missing file: %v %v", recs, err)
	}
	recs = serviceRecords{
		"pung": {Enabled: true},
		"new":  {Enabled: false, UpdateAdded: true},
	}
	if err := saveServiceRecords(base, recs); err != nil {
		t.Fatal(err)
	}
	back, err := loadServiceRecords(base)
	if err != nil {
		t.Fatal(err)
	}
	if !back["pung"].Enabled || back["new"].Enabled || !back["new"].UpdateAdded {
		t.Errorf("round trip lost data: %+v", back)
	}
	// No temp file is left beside it.
	entries, _ := os.ReadDir(base)
	for _, e := range entries {
		if e.Name() != "services.json" {
			t.Errorf("stray file %s after save", e.Name())
		}
	}
}

// The design's documented shape must read.
func TestServiceRecordsReadDesignShape(t *testing.T) {
	base := t.TempDir()
	if err := os.WriteFile(filepath.Join(base, "services.json"),
		[]byte(`{ "pung": { "enabled": true } }`), 0o644); err != nil {
		t.Fatal(err)
	}
	recs, err := loadServiceRecords(base)
	if err != nil || !recs["pung"].Enabled {
		t.Fatalf("got %+v, %v", recs, err)
	}
}

// A corrupt file is an error, not "no records": treating it as empty would
// make every service "not enabled" and stop them all.
func TestServiceRecordsCorruptIsAnError(t *testing.T) {
	base := t.TempDir()
	if err := os.WriteFile(filepath.Join(base, "services.json"), []byte(`{nope`), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := loadServiceRecords(base); err == nil {
		t.Fatal("corrupt services.json read as empty")
	}
}
