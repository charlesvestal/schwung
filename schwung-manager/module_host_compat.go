package main

// A MODULE'S OWN min_host_version (#643).
//
// The catalog's min_host_version is checked before download, but it is one
// value per catalog ENTRY, and custom installs (GitHub URL, uploaded tarball)
// have no catalog entry at all. A module may also declare min_host_version at
// the top level of its module.json, which ships with every release. The
// manager checks it after unpacking and before anything is renamed into
// place, on every install path, so a refused install or update leaves the
// installed version untouched. When the catalog and module.json both declare
// one, both are checked, so the stricter wins.
//
// The comparison is checkHostCompat's (isNewerSemver), including its
// fallback: an unreadable host/version.txt allows the install.
//
// The Schwung host makes the same check at load time (src/host/host_version.h
// and src/shared/host_compat.mjs), which covers side-loads and host
// downgrades the manager never sees.

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

// moduleJSONMinHost returns the top-level min_host_version of a module.json,
// or "" when it is absent, not a string, or the JSON does not parse.
func moduleJSONMinHost(data []byte) string {
	var mj struct {
		MinHostVersion any `json:"min_host_version"`
	}
	if json.Unmarshal(data, &mj) != nil {
		return ""
	}
	s, _ := mj.MinHostVersion.(string)
	return strings.TrimSpace(s)
}

// checkModuleJSONHostCompat refuses module.json content that needs a newer
// host. The error names the module so a multi-module message is readable.
func (app *App) checkModuleJSONHostCompat(id string, data []byte) error {
	if err := app.checkHostCompat(moduleJSONMinHost(data)); err != nil {
		if id == "" {
			return err
		}
		return fmt.Errorf("%s %w", id, err)
	}
	return nil
}

// checkStagedModulesHostCompat checks every module.json one level below
// staging (a module tarball is <id>/module.json). Used as the staging check of
// a catalog install, before the rename into place.
func (app *App) checkStagedModulesHostCompat(staging string) error {
	entries, err := os.ReadDir(staging)
	if err != nil {
		return nil
	}
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		data, err := os.ReadFile(filepath.Join(staging, e.Name(), "module.json"))
		if err != nil {
			continue
		}
		if err := app.checkModuleJSONHostCompat(e.Name(), data); err != nil {
			return err
		}
	}
	return nil
}
