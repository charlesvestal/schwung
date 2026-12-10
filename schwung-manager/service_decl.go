// schwung-manager/service_decl.go
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
)

// serviceIDRe limits a service id to what is safe as a file name: the id names
// services/<id>.log and services/<id>.pid.
var serviceIDRe = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]*$`)

// serviceDecl is a module's `service` block, resolved against where the module
// is installed. ID is the module's FOLDER name, which the manifest's id must
// match: findModuleDir, uninstall and the record all key by folder, so a
// manifest naming another module's id cannot borrow that module's record. Err is set when the block is present but refused; such a
// service is listed (so the page can say why) and never started.
type serviceDecl struct {
	ID        string
	Name      string
	ModuleDir string
	ExecAbs   string
	Exec      string // as declared, relative to ModuleDir
	Err       error
}

// parseServiceDecl reads the `service` block from a module.json. Returns nil
// when the manifest declares no service, or cannot be read at all.
func parseServiceDecl(manifestPath, moduleDir string) *serviceDecl {
	raw, err := os.ReadFile(manifestPath)
	if err != nil {
		return nil
	}
	var doc struct {
		ID      string          `json:"id"`
		Name    string          `json:"name"`
		Service json.RawMessage `json:"service"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil || len(doc.Service) == 0 || string(doc.Service) == "null" {
		return nil
	}
	d := &serviceDecl{ID: filepath.Base(moduleDir), Name: doc.Name, ModuleDir: moduleDir}
	if d.Name == "" {
		d.Name = d.ID
	}
	if !serviceIDRe.MatchString(d.ID) {
		d.Err = fmt.Errorf("service: module folder %q is not a module id ([a-z0-9][a-z0-9_-]*)", d.ID)
		return d
	}
	if doc.ID != d.ID {
		d.Err = fmt.Errorf("service: module id %q does not match its folder name %q", doc.ID, d.ID)
		return d
	}
	// The block takes exec and nothing else. Refusing unknown keys also means
	// the block can never carry a key the host reads from module.json by
	// first occurrence (see checkBootTargetShadowing).
	var block struct {
		Exec string `json:"exec"`
	}
	dec := json.NewDecoder(bytes.NewReader(doc.Service))
	dec.DisallowUnknownFields()
	if doc.Service[0] != '{' {
		d.Err = fmt.Errorf("service: must be an object like {\"exec\": \"service.sh\"}")
		return d
	}
	if err := dec.Decode(&block); err != nil {
		d.Err = fmt.Errorf("service: %v (only \"exec\" is allowed)", err)
		return d
	}
	// Check only: this runs on every listing. The exec bit is fixed when the
	// service starts (spawn).
	execAbs, err := checkPayloadExec("service exec", moduleDir, block.Exec)
	if err != nil {
		d.Err = err
		return d
	}
	d.ExecAbs, d.Exec = execAbs, block.Exec
	return d
}

// scanServices walks every installed module and returns the services they
// declare, keyed by folder name. This is the only discovery: it runs when the
// manager starts and whenever services are listed, never in the background.
//
// A folder name found in more than one install folder is refused everywhere:
// which copy is "the" module would otherwise depend on scan order.
func scanServices(basePath string) map[string]*serviceDecl {
	copies := map[string][]string{} // folder name -> module dirs with a module.json
	var order []string
	for _, dir := range moduleInstallDirs(basePath) {
		entries, err := os.ReadDir(dir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			modDir := filepath.Join(dir, e.Name())
			if _, err := os.Stat(filepath.Join(modDir, "module.json")); err != nil {
				continue
			}
			if copies[e.Name()] == nil {
				order = append(order, e.Name())
			}
			copies[e.Name()] = append(copies[e.Name()], modDir)
		}
	}
	out := map[string]*serviceDecl{}
	for _, name := range order {
		dirs := copies[name]
		var d *serviceDecl
		for _, modDir := range dirs {
			if d = parseServiceDecl(filepath.Join(modDir, "module.json"), modDir); d != nil {
				break
			}
		}
		if d == nil {
			continue
		}
		if len(dirs) > 1 {
			d.Err = fmt.Errorf("service: module %q is installed more than once (%s)",
				name, strings.Join(dirs, ", "))
			d.ExecAbs = ""
		}
		out[name] = d
	}
	return out
}
