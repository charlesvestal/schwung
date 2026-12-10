// schwung-manager/service_supervisor.go
//
// Starts, limits and supervises module services. See
// docs/plans/2026-12-10-module-services-design.md and docs/MODULES.md
// ("Background services").
package main

import (
	"errors"
	"fmt"
	"log/slog"
	"os"
	"os/exec"
	"os/user"
	"path/filepath"
	"strconv"
	"sync"
	"syscall"
	"time"
)

// Service states as the API and the pages show them.
const (
	svcStarting   = "starting"
	svcRunning    = "running"
	svcRestarting = "restarting" // crashed, waiting out the backoff
	svcStopped    = "stopped"
	svcExited     = "exited" // exit code 0: finished on purpose
	svcFailed     = "failed" // crash loop, left alone
	svcNotEnabled = "not_enabled"
	svcUpdateAdd  = "update_added"
	svcInvalid    = "invalid" // the service block was refused
	svcMissing    = "missing" // recorded, but the module is gone from disk
)

// serviceClock is time as the supervisor sees it; tests swap in a fake so a
// minute of backoff takes no real time.
type serviceClock interface {
	Now() time.Time
	After(d time.Duration) <-chan time.Time
}

type realClock struct{}

func (realClock) Now() time.Time                         { return time.Now() }
func (realClock) After(d time.Duration) <-chan time.Time { return time.After(d) }

// servicePATH is the whole environment PATH a service gets.
const servicePATH = "/usr/sbin:/usr/bin:/sbin:/bin"

// ServiceManager owns every module service's process. All of its exported
// methods are safe on a nil receiver, so code paths and tests that build an
// App without one keep working.
type ServiceManager struct {
	basePath string
	logger   *slog.Logger
	clock    serviceClock

	stopTimeout  time.Duration // SIGTERM to SIGKILL
	pollInterval time.Duration // how often an adopted service is checked
	backoffMin   time.Duration
	backoffMax   time.Duration
	quickRun     time.Duration // a crash this soon after starting counts toward failed
	resetRun     time.Duration // a run this long resets the backoff
	crashLimit   int

	// onSpawn, when set, is told the pid of every process started. Tests use
	// it to kill whatever they started, even when they fail.
	onSpawn func(pid int)
	// beforeReap, when set, is called just before a leader is reaped (tests).
	beforeReap func(pid int)

	mu       sync.Mutex
	runs     map[string]*serviceRun
	detached chan struct{}
	detachMu sync.Once
	recMu    sync.Mutex // serialises read-modify-write of services.json

	// One lock per service id, held across each switch (Enable, Disable,
	// Restart, uninstall) and across an install from BeforeInstall to
	// AfterInstall, so the record and the process cannot be changed by two
	// actions at once.
	idLocksMu sync.Mutex
	idLocks   map[string]*sync.Mutex
}

// lockID locks one service id and returns the unlock.
func (m *ServiceManager) lockID(id string) func() {
	m.idLocksMu.Lock()
	if m.idLocks == nil {
		m.idLocks = map[string]*sync.Mutex{}
	}
	l := m.idLocks[id]
	if l == nil {
		l = &sync.Mutex{}
		m.idLocks[id] = l
	}
	m.idLocksMu.Unlock()
	l.Lock()
	return l.Unlock
}

// serviceRun is one supervised service. Fields under "status" are guarded by
// ServiceManager.mu.
type serviceRun struct {
	decl *serviceDecl

	// status
	state    string
	since    time.Time
	restarts int
	pid      int
	err      string

	stopCh   chan struct{}
	stopOnce sync.Once
	done     chan struct{}
}

func (r *serviceRun) requestStop() { r.stopOnce.Do(func() { close(r.stopCh) }) }

func (r *serviceRun) finished() bool {
	select {
	case <-r.done:
		return true
	default:
		return false
	}
}

// serviceStatus is a snapshot of a run's status.
type serviceStatus struct {
	State    string
	Since    time.Time
	Restarts int
	PID      int
	Error    string
}

func NewServiceManager(basePath string, logger *slog.Logger) *ServiceManager {
	return &ServiceManager{
		basePath:     basePath,
		logger:       logger,
		clock:        realClock{},
		stopTimeout:  10 * time.Second,
		pollInterval: 2 * time.Second,
		backoffMin:   time.Second,
		backoffMax:   60 * time.Second,
		quickRun:     30 * time.Second,
		resetRun:     5 * time.Minute,
		crashLimit:   5,
		runs:         map[string]*serviceRun{},
		detached:     make(chan struct{}),
	}
}

func (m *ServiceManager) servicesDir() string { return filepath.Join(m.basePath, "services") }

// logPath and pidPath return "" for an id that is not a valid module id, so
// no caller can build a path from one.
func (m *ServiceManager) logPath(id string) string {
	if !serviceIDRe.MatchString(id) {
		return ""
	}
	return filepath.Join(m.servicesDir(), id+".log")
}
func (m *ServiceManager) pidPath(id string) string {
	if !serviceIDRe.MatchString(id) {
		return ""
	}
	return filepath.Join(m.servicesDir(), id+".pid")
}

// runtimeStatus returns the supervisor's view of a service, if it has one.
func (m *ServiceManager) runtimeStatus(id string) (serviceStatus, bool) {
	if m == nil {
		return serviceStatus{}, false
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	r := m.runs[id]
	if r == nil {
		return serviceStatus{}, false
	}
	return serviceStatus{State: r.state, Since: r.since, Restarts: r.restarts, PID: r.pid, Error: r.err}, true
}

func (m *ServiceManager) setStatus(r *serviceRun, state, errMsg string) {
	m.mu.Lock()
	r.state, r.err = state, errMsg
	if state != svcRunning {
		r.pid = 0
	}
	r.since = m.clock.Now()
	m.mu.Unlock()
}

func (m *ServiceManager) setRunning(r *serviceRun, pid int, since time.Time) {
	m.mu.Lock()
	r.state, r.err, r.pid, r.since = svcRunning, "", pid, since
	m.mu.Unlock()
}

// Start supervises a service by module id. Already supervised: no-op. A
// finished run (exited, failed, stopped) is replaced by a fresh one, so this
// is also what clears "failed".
func (m *ServiceManager) Start(id string) error {
	if m == nil {
		return errors.New("services are not available")
	}
	d := scanServices(m.basePath)[id]
	if d == nil {
		return fmt.Errorf("%s declares no service", id)
	}
	if d.Err != nil {
		return d.Err
	}
	m.startDecl(d, nil)
	return nil
}

// adoptee is a service still running from a previous manager.
type adoptee struct {
	pid   int
	start string // process start time, from the pid file
	since time.Time
}

func (m *ServiceManager) startDecl(d *serviceDecl, adopt *adoptee) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if r := m.runs[d.ID]; r != nil && !r.finished() {
		return
	}
	select {
	case <-m.detached:
		return // shutting down
	default:
	}
	r := &serviceRun{decl: d, state: svcStarting, stopCh: make(chan struct{}), done: make(chan struct{})}
	m.runs[d.ID] = r
	go m.supervise(r, adopt)
}

// Stop stops a service and waits until it is gone. Not supervised: no-op.
func (m *ServiceManager) Stop(id string) {
	if m == nil {
		return
	}
	m.mu.Lock()
	r := m.runs[id]
	m.mu.Unlock()
	if r == nil {
		return
	}
	r.requestStop()
	<-r.done
	m.mu.Lock()
	if r.state != svcStopped {
		r.state, r.pid = svcStopped, 0
		r.since = m.clock.Now()
	}
	m.mu.Unlock()
}

// isSupervised reports whether a service has a live supervisor (running or
// waiting to restart).
func (m *ServiceManager) isSupervised(id string) bool {
	if m == nil {
		return false
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	r := m.runs[id]
	return r != nil && !r.finished()
}

// forget drops a service's runtime status (after an uninstall).
func (m *ServiceManager) forget(id string) {
	m.mu.Lock()
	delete(m.runs, id)
	m.mu.Unlock()
}

// Detach ends supervision without stopping anything. Services run in their
// own session and keep running; the next manager adopts them from their pid
// files.
func (m *ServiceManager) Detach() {
	if m == nil {
		return
	}
	m.detachMu.Do(func() { close(m.detached) })
}

// stopAllForTest stops every service; tests only.
func (m *ServiceManager) stopAllForTest() {
	m.mu.Lock()
	ids := make([]string, 0, len(m.runs))
	for id := range m.runs {
		ids = append(ids, id)
	}
	m.mu.Unlock()
	for _, id := range ids {
		m.Stop(id)
	}
	m.Detach() // ends the log trimmer
}

type runEnd int

const (
	endCrash runEnd = iota
	endClean
	endStopped
	endDetached
)

func (m *ServiceManager) supervise(r *serviceRun, adopt *adoptee) {
	defer close(r.done)
	backoff := m.backoffMin
	quick := 0
	for {
		var started time.Time
		var end runEnd
		var why string
		if adopt != nil {
			started = adopt.since
			m.setRunning(r, adopt.pid, started)
			end, why = m.watchAdopted(r, adopt.pid, adopt.start)
			adopt = nil
		} else {
			cmd, err := m.spawn(r.decl)
			if err != nil {
				m.logger.Error("service start failed", "id", r.decl.ID, "err", err)
				m.setStatus(r, svcFailed, err.Error())
				return
			}
			started = m.clock.Now()
			m.setRunning(r, cmd.Process.Pid, started)
			m.logger.Info("service started", "id", r.decl.ID, "pid", cmd.Process.Pid)
			end, why = m.watchChild(r, cmd)
		}

		switch end {
		case endStopped:
			m.setStatus(r, svcStopped, "")
			m.logger.Info("service stopped", "id", r.decl.ID)
			return
		case endDetached:
			return
		case endClean:
			m.setStatus(r, svcExited, "")
			m.logger.Info("service exited", "id", r.decl.ID)
			return
		}

		ran := m.clock.Now().Sub(started)
		if ran >= m.resetRun {
			backoff, quick = m.backoffMin, 0
		}
		if ran < m.quickRun {
			quick++
		} else {
			quick = 0
		}
		if quick >= m.crashLimit {
			msg := fmt.Sprintf("crashed %d times in a row, each within %s of starting (last: %s)",
				quick, m.quickRun, why)
			m.logger.Warn("service failed", "id", r.decl.ID, "reason", msg)
			m.setStatus(r, svcFailed, msg)
			return
		}
		m.logger.Warn("service crashed, restarting", "id", r.decl.ID, "reason", why, "delay", backoff)
		m.setStatus(r, svcRestarting, why)
		select {
		case <-m.clock.After(backoff):
		case <-r.stopCh:
			m.setStatus(r, svcStopped, "")
			return
		case <-m.detached:
			return
		}
		backoff *= 2
		if backoff > m.backoffMax {
			backoff = m.backoffMax
		}
		// Re-read the declaration: the module may have been removed from
		// disk, or its service block changed, while we waited.
		d := parseServiceDecl(filepath.Join(r.decl.ModuleDir, "module.json"), r.decl.ModuleDir)
		if d == nil || d.Err != nil {
			msg := "the module or its service is no longer on disk"
			if d != nil && d.Err != nil {
				msg = d.Err.Error()
			}
			m.setStatus(r, svcStopped, msg)
			return
		}
		m.mu.Lock()
		r.decl = d
		r.restarts++
		m.mu.Unlock()
	}
}

// serviceCredential is who a service runs as: ableton when the manager is
// root, otherwise the manager's own user. Never root.
func serviceCredential() (*syscall.Credential, error) {
	if os.Geteuid() != 0 {
		return nil, nil
	}
	u, err := user.Lookup("ableton")
	if err != nil {
		return nil, fmt.Errorf("user ableton not found; a service never runs as root: %w", err)
	}
	uid, _ := strconv.Atoi(u.Uid)
	gid, _ := strconv.Atoi(u.Gid)
	if uid == 0 {
		return nil, errors.New("user ableton is uid 0; a service never runs as root")
	}
	var groups []uint32
	if ids, err := u.GroupIds(); err == nil {
		for _, g := range ids {
			if n, err := strconv.Atoi(g); err == nil {
				groups = append(groups, uint32(n))
			}
		}
	}
	return &syscall.Credential{Uid: uint32(uid), Gid: uint32(gid), Groups: groups}, nil
}

// spawn starts one run of a service: own session, module folder as working
// directory, a minimal environment, output appended to its log, limits
// applied. Writes the pid file.
func (m *ServiceManager) spawn(d *serviceDecl) (*exec.Cmd, error) {
	cred, err := serviceCredential()
	if err != nil {
		return nil, err
	}
	// The only place the exec bit is added, and it must resolve to the same
	// file the declaration named.
	execAbs, err := resolvePayloadExec("service exec", d.ModuleDir, d.Exec)
	if err != nil {
		return nil, err
	}
	if execAbs != d.ExecAbs {
		return nil, fmt.Errorf("service exec %q changed since it was read", d.Exec)
	}
	if m.logPath(d.ID) == "" {
		return nil, fmt.Errorf("service id %q is not a valid module id", d.ID)
	}
	if err := os.MkdirAll(m.servicesDir(), 0o755); err != nil {
		return nil, err
	}
	logPath := m.logPath(d.ID)
	if err := trimServiceLog(logPath, serviceLogMax, serviceLogKeep); err != nil {
		m.logger.Warn("service log trim", "id", d.ID, "err", err)
	}
	logf, err := openServiceFile(logPath, os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o644)
	if err != nil {
		return nil, fmt.Errorf("opening the service log: %w", err)
	}
	defer logf.Close() // the child has its own copy once started
	fmt.Fprintf(logf, "[schwung-manager %s] starting %s\n", time.Now().Format(time.RFC3339), d.ExecAbs)

	cmd := serviceCommand(d.ExecAbs)
	cmd.Dir = d.ModuleDir
	cmd.Env = []string{
		"PATH=" + servicePATH,
		"SCHWUNG_MODULE_DIR=" + d.ModuleDir,
		"SCHWUNG_MODULE_ID=" + d.ID,
	}
	cmd.Stdout = logf
	cmd.Stderr = logf
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Credential: cred}
	if err := cmd.Start(); err != nil {
		return nil, fmt.Errorf("starting %s: %w", d.ExecAbs, err)
	}
	if m.onSpawn != nil {
		m.onSpawn(cmd.Process.Pid)
	}
	if err := writeServicePIDFile(m.pidPath(d.ID), cmd.Process.Pid); err != nil {
		m.logger.Warn("service pid file", "id", d.ID, "err", err)
	}
	return cmd, nil
}

func (m *ServiceManager) appendLog(id, msg string) {
	if m.logPath(id) == "" {
		return
	}
	f, err := openServiceFile(m.logPath(id), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o644)
	if err != nil {
		return
	}
	fmt.Fprintf(f, "[schwung-manager %s] %s\n", time.Now().Format(time.RFC3339), msg)
	f.Close()
}

// watchChild waits for a service the manager started.
//
// On Linux the leader's exit is noticed without reaping it (waitid with
// WNOWAIT). Until it is reaped, its pid stays reserved, so the group id the
// manager signals cannot have been handed to another process. The group is
// cleaned up first; only then is the leader reaped. Elsewhere the leader is
// reaped first, as before.
func (m *ServiceManager) watchChild(r *serviceRun, cmd *exec.Cmd) (runEnd, string) {
	pid := cmd.Process.Pid
	gone := make(chan struct{})   // the leader has exited (on Linux: not yet reaped)
	reap := make(chan struct{})   // closed to let the leader be reaped
	reaped := make(chan struct{}) // cmd.Wait has returned
	var clean, known bool
	go func() {
		clean, known = waitExitNoReap(pid)
		if known {
			close(gone)
			<-reap
		}
		cmd.Wait()
		if !known {
			clean = cmd.ProcessState.Success()
			close(gone)
		}
		close(reaped)
	}()
	var reapOnce sync.Once
	release := func() {
		if m.beforeReap != nil {
			m.beforeReap(pid)
		}
		reapOnce.Do(func() { close(reap) })
		<-reaped
	}
	select {
	case <-gone:
		os.Remove(m.pidPath(r.decl.ID))
		if clean {
			// Finished on purpose, and so is everything it started: a child
			// left running would be outside supervision, and Enable would
			// start a second copy beside it. TERM, then KILL after the stop
			// timeout. (A child that called setsid has its own group and is
			// out of reach.)
			if groupHasOthers(pid) {
				m.terminate(pid, gone, "", r.decl.ID)
			}
			release()
			m.appendLog(r.decl.ID, "exited with code 0")
			return endClean, ""
		}
		// Anything the service left behind in its group goes with it, so a
		// restart does not run next to an orphan of the last run.
		killGroup(pid, syscall.SIGKILL)
		release()
		why := cmd.ProcessState.String()
		m.appendLog(r.decl.ID, "ended: "+why)
		return endCrash, why
	case <-r.stopCh:
		m.terminate(pid, gone, "", r.decl.ID)
		release()
		os.Remove(m.pidPath(r.decl.ID))
		m.appendLog(r.decl.ID, "stopped")
		return endStopped, ""
	case <-m.detached:
		return endDetached, ""
	}
}

// watchAdopted checks an adopted service every pollInterval. It is not the
// manager's child, so its exit code is unknown and an exit counts as a crash.
func (m *ServiceManager) watchAdopted(r *serviceRun, pid int, start string) (runEnd, string) {
	for {
		select {
		case <-m.clock.After(m.pollInterval):
			if !m.ownsProcess(pid, start, r.decl.ID) {
				// Gone, or no longer provably this service: its pid may name
				// another process now, so nothing is signalled. Children it
				// left in its group are not reached.
				os.Remove(m.pidPath(r.decl.ID))
				m.appendLog(r.decl.ID, "ended (adopted; exit status unknown)")
				return endCrash, "ended while adopted; exit status unknown"
			}
		case <-r.stopCh:
			m.terminate(pid, nil, start, r.decl.ID)
			os.Remove(m.pidPath(r.decl.ID))
			m.appendLog(r.decl.ID, "stopped")
			return endStopped, ""
		case <-m.detached:
			return endDetached, ""
		}
	}
}

// terminate sends SIGTERM to a service's process group and SIGKILL after
// stopTimeout if anything in the group is still there. exited, when given, is
// closed once the manager's own child has exited; without it (an adopted
// service) the leader is checked by pid and start time, and nothing is
// signalled once it no longer checks out.
func (m *ServiceManager) terminate(pgid int, exited <-chan struct{}, start, id string) {
	if pgid <= 1 {
		return
	}
	// A process the manager did not start is signalled only while it is
	// still, provably, this service.
	if exited == nil && !m.ownsProcess(pgid, start, id) {
		return
	}
	leaderAlive := func() bool {
		if exited != nil {
			select {
			case <-exited:
				return false
			default:
				return true // our child, not yet reaped, so its pid is still ours
			}
		}
		return m.ownsProcess(pgid, start, id)
	}
	// The group, and the leader by pid as well: if the leader somehow is not
	// a group leader, the group signal misses it.
	signal := func(sig syscall.Signal) {
		if exited == nil && !leaderAlive() {
			return
		}
		killGroup(pgid, sig)
		if leaderAlive() {
			syscall.Kill(pgid, sig)
		}
	}
	signal(syscall.SIGTERM)
	deadline := m.clock.After(m.stopTimeout)
	for {
		if !leaderAlive() && !groupHasOthers(pgid) {
			return
		}
		select {
		case <-deadline:
			signal(syscall.SIGKILL)
			if exited != nil {
				select {
				case <-exited:
				case <-time.After(5 * time.Second):
					m.logger.Error("service did not die after SIGKILL", "pid", pgid)
				}
			}
			return
		case <-time.After(20 * time.Millisecond):
		}
	}
}

// killGroup signals a service's process group. It refuses pgid <= 1: kill(0)
// signals the manager's own group and kill(-1) every process on the device.
func killGroup(pgid int, sig syscall.Signal) error {
	if pgid <= 1 {
		return syscall.EINVAL
	}
	return syscall.Kill(-pgid, sig)
}

// ownsProcess reports whether pid is still the process started at `start`,
// leading its own session, running as the service user, with this service's
// id in its environment (the last two on Linux).
func (m *ServiceManager) ownsProcess(pid int, start, id string) bool {
	return isServiceProcess(pid, start) && processBelongsToService(pid, id, serviceUID())
}

// serviceUID is the uid services run as.
func serviceUID() uint32 {
	if cred, err := serviceCredential(); err == nil && cred != nil {
		return cred.Uid
	}
	return uint32(os.Getuid())
}

// adoptable reads a service's pid file and returns the process when it is
// still the one that was started (same pid and start time) and still leads
// its own session and group. A stale pid file is removed.
func (m *ServiceManager) adoptable(d *serviceDecl) *adoptee {
	path := m.pidPath(d.ID)
	if path == "" {
		return nil
	}
	pid, start, ok := readServicePIDFile(path)
	if !ok || !m.ownsProcess(pid, start, d.ID) {
		os.Remove(path)
		return nil
	}
	since := m.clock.Now()
	if info, err := os.Stat(path); err == nil {
		since = info.ModTime()
	}
	return &adoptee{pid: pid, start: start, since: since}
}

// StartAll runs once when the manager starts: adopt services still running
// from the previous manager, stop any running service that is not enabled,
// then start the enabled ones that are not running. Also starts the log
// trimmer.
func (m *ServiceManager) StartAll() {
	if m == nil {
		return
	}
	go m.trimLogsPeriodically()
	decls := scanServices(m.basePath)
	recs, err := loadServiceRecords(m.basePath)
	if err != nil {
		// Without the records nothing can say which services are on. Start
		// nothing and stop nothing: a running service is left as it is. The
		// pages show the error.
		m.logger.Error("services.json unreadable; services neither started nor stopped", "err", err)
		return
	}
	for id, d := range decls {
		if d.Err != nil {
			m.logger.Warn("service refused", "id", id, "err", d.Err)
			continue
		}
		a := m.adoptable(d)
		if a == nil {
			continue
		}
		if recs[id].enabledFor(d) {
			m.logger.Info("service adopted", "id", id, "pid", a.pid)
			m.startDecl(d, a)
			continue
		}
		m.logger.Info("stopping a running service that is not enabled", "id", id, "pid", a.pid)
		go func(id string, a *adoptee) {
			m.terminate(a.pid, nil, a.start, id)
			os.Remove(m.pidPath(id))
		}(id, a)
	}
	for id, d := range decls {
		if recs[id].enabledFor(d) {
			m.startDecl(d, nil) // no-op for the adopted ones
		}
	}
}

// trimLogsPeriodically checks every service log once a minute.
func (m *ServiceManager) trimLogsPeriodically() {
	t := time.NewTicker(time.Minute)
	defer t.Stop()
	for {
		select {
		case <-m.detached:
			return
		case <-t.C:
			logs, _ := filepath.Glob(filepath.Join(m.servicesDir(), "*.log"))
			for _, p := range logs {
				if err := trimServiceLog(p, serviceLogMax, serviceLogKeep); err != nil {
					m.logger.Warn("service log trim", "path", p, "err", err)
				}
			}
		}
	}
}
