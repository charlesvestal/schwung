// schwung-manager/service_state.go
package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
)

// serviceRecord is one entry of services.json: whether the user (or a first
// install through the manager) switched the service on.
//
// UpdateAdded marks a service that an UPDATE introduced. It is recorded off,
// and the module page offers Enable with a notice. Kept in the file so the
// notice survives a manager restart.
type serviceRecord struct {
	Enabled     bool `json:"enabled"`
	UpdateAdded bool `json:"update_added,omitempty"`
}

type serviceRecords map[string]serviceRecord

func serviceRecordsPath(basePath string) string {
	return filepath.Join(basePath, "services.json")
}

// loadServiceRecords reads services.json. A missing file is an empty set; a
// file that does not parse is an error, because reading it as empty would
// turn every service off.
func loadServiceRecords(basePath string) (serviceRecords, error) {
	raw, err := os.ReadFile(serviceRecordsPath(basePath))
	if os.IsNotExist(err) {
		return serviceRecords{}, nil
	}
	if err != nil {
		return nil, err
	}
	recs := serviceRecords{}
	if err := json.Unmarshal(raw, &recs); err != nil {
		return nil, fmt.Errorf("parsing %s: %w", serviceRecordsPath(basePath), err)
	}
	return recs, nil
}

// saveServiceRecords writes services.json through a temp file and a rename, so
// a power cut leaves the old file or the new one, never half of one.
func saveServiceRecords(basePath string, recs serviceRecords) error {
	data, err := json.MarshalIndent(recs, "", "  ")
	if err != nil {
		return err
	}
	data = append(data, '\n')
	path := serviceRecordsPath(basePath)
	tmp, err := os.CreateTemp(basePath, ".services.json.*")
	if err != nil {
		return fmt.Errorf("staging %s: %w", path, err)
	}
	tmpPath := tmp.Name()
	defer func() {
		tmp.Close()
		os.Remove(tmpPath) // no-op after a successful rename
	}()
	if _, err := tmp.Write(data); err != nil {
		return err
	}
	if err := tmp.Chmod(0o644); err != nil {
		return err
	}
	if err := tmp.Sync(); err != nil {
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmpPath, path)
}
