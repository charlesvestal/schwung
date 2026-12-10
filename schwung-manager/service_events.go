// schwung-manager/service_events.go
//
// What installs, updates, uninstalls and the user's switch do to services.json.
// The rules are the table in docs/plans/2026-12-10-module-services-design.md:
//
//	first install through the manager      -> on, started
//	update that newly adds a service       -> off, flagged "update adds"
//	update, service already recorded       -> setting kept; stopped around the files
//	service on disk with no record         -> "not enabled", never started
//	disable / enable                       -> off and stopped / on and started
//	uninstall                              -> stopped, record removed
//	module removed by other means          -> stopped, record kept
package main

import (
	"errors"
	"fmt"
	"os"
	"sort"
	"time"
)

// ServiceInfo is one service as the API and the pages show it.
type ServiceInfo struct {
	ID          string    `json:"id"`
	Name        string    `json:"name"`
	State       string    `json:"state"`
	Since       time.Time `json:"since,omitzero"`
	Restarts    int       `json:"restarts"`
	Enabled     bool      `json:"enabled"`
	UpdateAdded bool      `json:"update_added"`
	Error       string    `json:"error,omitempty"`
	PID         int       `json:"pid,omitempty"`
}

// serviceInstallPre is what an install needs to remember from before the
// files change.
type serviceInstallPre struct {
	existed    bool // the module was on disk
	hadService bool // and its old version declared a service
	wasRunning bool // and that service was supervised, so it was stopped
	dependency bool // installed because another module requires it: never switched on
	unlock     func()
}

// BeforeInstall runs just before an install or update changes a module's
// files. It stops the module's service if it is running.
// asDependency marks a module installed because another one requires it.
func (m *ServiceManager) BeforeInstall(id string, existed, asDependency bool) serviceInstallPre {
	if m == nil {
		return serviceInstallPre{}
	}
	// Held until AfterInstall: no switch may start the service on files that
	// are half replaced.
	pre := serviceInstallPre{existed: existed, dependency: asDependency, unlock: m.lockID(id)}
	if existed {
		pre.hadService = scanServices(m.basePath)[id] != nil
	}
	if m.isSupervised(id) {
		pre.wasRunning = true
		m.Stop(id)
	}
	return pre
}

// AfterInstall applies the services.json rules once the new files are in
// place. ok=false means the install failed; then only a service that was
// stopped for it is started again.
func (m *ServiceManager) AfterInstall(id string, pre serviceInstallPre, ok bool) {
	if m == nil {
		return
	}
	if pre.unlock != nil {
		defer pre.unlock()
	}
	m.recMu.Lock()
	defer m.recMu.Unlock()
	recs, err := loadServiceRecords(m.basePath)
	if err != nil {
		m.logger.Error("services.json unreadable; service left alone", "id", id, "err", err)
		return
	}
	rec, hasRec := recs[id]
	if !ok {
		if pre.wasRunning && rec.enabledFor(scanServices(m.basePath)[id]) {
			m.startIfValid(id)
		}
		return
	}
	d := scanServices(m.basePath)[id]
	if d == nil {
		// This version declares no service. A record for one it used to
		// declare goes, so a later update that brings it back counts as new.
		if hasRec {
			delete(recs, id)
			m.saveRecords(recs)
		}
		m.forget(id)
		return
	}
	if d.Err != nil {
		// Refused: no record is created or changed, and it never starts.
		m.logger.Warn("service refused", "id", id, "err", d.Err)
		return
	}
	switch {
	case hasRec:
		// Setting kept. An update through the manager of the same folder may
		// change the exec; a record for another folder stays as it is (and
		// so "not enabled"). Starting afresh also clears "failed".
		if rec.Enabled && rec.Dir == d.ModuleDir {
			if rec.Exec != d.ExecAbs {
				rec.Exec = d.ExecAbs
				recs[id] = rec
				m.saveRecords(recs)
			}
			m.startIfValid(id)
		}
	case pre.dependency:
		// Installed for another module: found, not enabled. The user can
		// switch it on from its page.
	case !pre.existed:
		recs[id] = serviceRecord{Enabled: true, Dir: d.ModuleDir, Exec: d.ExecAbs}
		m.saveRecords(recs)
		m.logger.Info("service recorded on (first install)", "id", id)
		m.startIfValid(id)
	case !pre.hadService:
		// An update added this service.
		recs[id] = serviceRecord{Enabled: false, UpdateAdded: true}
		m.saveRecords(recs)
		m.logger.Info("service recorded off (added by an update)", "id", id)
	default:
		// On disk with a service and no record: found, not enabled. An update
		// through the manager does not change that.
	}
}

func (m *ServiceManager) startIfValid(id string) {
	if err := m.Start(id); err != nil {
		m.logger.Warn("service not started", "id", id, "err", err)
	}
}

func (m *ServiceManager) saveRecords(recs serviceRecords) {
	if err := saveServiceRecords(m.basePath, recs); err != nil {
		m.logger.Error("writing services.json", "err", err)
	}
}

// Uninstalled stops a module's service and removes its record. Called before
// the module's files are deleted.
func (m *ServiceManager) Uninstalled(id string) {
	if m == nil {
		return
	}
	defer m.lockID(id)()
	m.uninstalled(id)
}

func (m *ServiceManager) uninstalled(id string) {
	m.Stop(id)
	m.forget(id)
	// The service is gone, so are its log and pid file. os.Remove deletes a
	// symlink itself, never what it points at.
	for _, p := range []string{m.logPath(id), m.pidPath(id)} {
		if p != "" {
			os.Remove(p)
		}
	}
	m.recMu.Lock()
	defer m.recMu.Unlock()
	recs, err := loadServiceRecords(m.basePath)
	if err != nil {
		m.logger.Error("services.json unreadable; record not removed", "id", id, "err", err)
		return
	}
	if _, ok := recs[id]; ok {
		delete(recs, id)
		m.saveRecords(recs)
	}
}

// errNoService is returned for an id whose module declares no service.
var errNoService = errors.New("no such service")

// Enable records a service on and starts it.
func (m *ServiceManager) Enable(id string) error {
	if m == nil {
		return errNoService
	}
	defer m.lockID(id)()
	d := scanServices(m.basePath)[id]
	if d == nil {
		return fmt.Errorf("%s: %w", id, errNoService)
	}
	if d.Err != nil {
		return d.Err
	}
	if err := m.setRecord(id, serviceRecord{Enabled: true, Dir: d.ModuleDir, Exec: d.ExecAbs}); err != nil {
		return err
	}
	// Start replaces a finished run, which clears "failed" and "exited"; a
	// running service is left as it is.
	return m.Start(id)
}

// Disable records a service off and stops it. For a module no longer on disk
// it removes the record instead.
func (m *ServiceManager) Disable(id string) error {
	if m == nil {
		return errNoService
	}
	defer m.lockID(id)()
	if scanServices(m.basePath)[id] == nil {
		if recs, _ := m.records(); !hasKey(recs, id) {
			return fmt.Errorf("%s: %w", id, errNoService)
		}
		// The module is gone from disk: switching it off is removing it.
		m.uninstalled(id)
		return nil
	}
	if err := m.setRecord(id, serviceRecord{Enabled: false}); err != nil {
		return err
	}
	m.Stop(id)
	return nil
}

// Restart stops and starts an enabled service. It is how a failed service is
// tried again.
func (m *ServiceManager) Restart(id string) error {
	if m == nil {
		return errNoService
	}
	defer m.lockID(id)()
	d := scanServices(m.basePath)[id]
	if d == nil {
		return fmt.Errorf("%s: %w", id, errNoService)
	}
	if recs, _ := m.records(); !recs[id].enabledFor(d) {
		return fmt.Errorf("%s: the service is not enabled", id)
	}
	m.Stop(id)
	return m.Start(id)
}

func (m *ServiceManager) setRecord(id string, rec serviceRecord) error {
	m.recMu.Lock()
	defer m.recMu.Unlock()
	recs, err := loadServiceRecords(m.basePath)
	if err != nil {
		return err
	}
	recs[id] = rec
	return saveServiceRecords(m.basePath, recs)
}

// records reads services.json for a read-only view. An unreadable file gives
// an empty set and the error, which the pages show.
func (m *ServiceManager) records() (serviceRecords, error) {
	recs, err := loadServiceRecords(m.basePath)
	if err != nil {
		return serviceRecords{}, err
	}
	return recs, nil
}

// List returns every service: declared by an installed module, or recorded
// for a module that is no longer on disk. Sorted by id. A supervised service
// whose module has gone is stopped here; this is how "removed by other means"
// is noticed, since nothing rescans in the background.
func (m *ServiceManager) List() []ServiceInfo {
	if m == nil {
		return nil
	}
	decls := scanServices(m.basePath)
	recs, recErr := m.records()
	ids := map[string]bool{}
	for id := range decls {
		ids[id] = true
	}
	for id := range recs {
		ids[id] = true
	}
	out := make([]ServiceInfo, 0, len(ids))
	for id := range ids {
		out = append(out, m.info(id, decls[id], recs, recErr))
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// Info returns one service. ok is false when the module declares none and
// nothing is recorded for it.
func (m *ServiceManager) Info(id string) (ServiceInfo, bool) {
	if m == nil {
		return ServiceInfo{}, false
	}
	d := scanServices(m.basePath)[id]
	recs, recErr := m.records()
	if _, ok := recs[id]; d == nil && !ok {
		return ServiceInfo{}, false
	}
	return m.info(id, d, recs, recErr), true
}

func hasKey(recs serviceRecords, id string) bool {
	_, ok := recs[id]
	return ok
}

func (m *ServiceManager) info(id string, d *serviceDecl, recs serviceRecords, recErr error) ServiceInfo {
	rec, hasRec := recs[id]
	info := ServiceInfo{ID: id, Name: id, Enabled: rec.enabledFor(d), UpdateAdded: rec.UpdateAdded}
	if d != nil && d.Name != "" {
		info.Name = d.Name
	}
	rt, hasRT := m.runtimeStatus(id)
	sup := m.isSupervised(id)
	if hasRT {
		info.Restarts = rt.Restarts
	}
	switch {
	case d == nil:
		info.State = svcMissing
		info.Error = "the module is no longer installed"
		if sup {
			go func() {
				defer m.lockID(id)()
				m.Stop(id)
			}()
		}
	case d.Err != nil:
		info.State, info.Error = svcInvalid, d.Err.Error()
	case sup:
		info.State, info.Since, info.PID, info.Error = rt.State, rt.Since, rt.PID, rt.Error
	case !hasRec:
		info.State = svcNotEnabled
	case rec.Enabled && !rec.enabledFor(d):
		info.State = svcNotEnabled
		info.Error = "the module's folder or service script changed since the service was enabled; enable it again to run it"
	case !rec.Enabled && rec.UpdateAdded:
		info.State = svcUpdateAdd
	case !rec.Enabled:
		info.State = svcStopped
	case hasRT:
		info.State, info.Since, info.Error = rt.State, rt.Since, rt.Error
	default:
		info.State = svcStopped
	}
	if recErr != nil && info.Error == "" {
		info.Error = "services.json is unreadable, so services were neither started nor stopped: " + recErr.Error()
	}
	return info
}
