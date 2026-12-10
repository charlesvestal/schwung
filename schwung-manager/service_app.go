// schwung-manager/service_app.go
//
// Module services as the rest of the manager sees them: install messages, the
// JSON API, and the module page's section.
package main

import (
	"encoding/json"
	"errors"
	"net/http"
	"net/url"
)

// serviceIDForInstall is the id a just-installed module's service is filed
// under: the manifest's id, else the folder name, as scanServices does.
func serviceIDForInstall(manifestID, dirName string) string {
	if manifestID != "" {
		return manifestID
	}
	return dirName
}

// serviceFlashSuffix is appended to an install or update message (already in
// the + for space form the redirects use).
func (app *App) serviceFlashSuffix(id string) string {
	info, ok := app.services.Info(id)
	if !ok || info.State == svcInvalid || info.State == svcMissing {
		return ""
	}
	switch {
	case info.Enabled:
		return ".+It+runs+a+background+service."
	case info.UpdateAdded:
		return ".+This+update+adds+a+background+service,+which+is+off+until+you+enable+it+on+the+module+page."
	}
	return ""
}

// registerServiceRoutes adds the service API and the module page's form
// actions. Sign-in and CSRF come from buildHandler like every other route;
// requests from the device itself pass both.
func (app *App) registerServiceRoutes(mux *http.ServeMux) {
	mux.HandleFunc("GET /api/services", app.handleAPIServices)
	mux.HandleFunc("POST /api/services/{id}/{action}", app.handleAPIServiceAction)
	mux.HandleFunc("POST /modules/{id}/service/{action}", app.handleModuleServiceAction)
}

// serviceAction runs enable, disable or restart. found is false for an
// unknown action.
func (app *App) serviceAction(id, action string) (found bool, err error) {
	switch action {
	case "enable":
		return true, app.services.Enable(id)
	case "disable":
		return true, app.services.Disable(id)
	case "restart":
		return true, app.services.Restart(id)
	}
	return false, nil
}

func (app *App) handleAPIServices(w http.ResponseWriter, r *http.Request) {
	list := app.services.List()
	if list == nil {
		list = []ServiceInfo{}
	}
	writeServiceJSON(w, http.StatusOK, list)
}

func (app *App) handleAPIServiceAction(w http.ResponseWriter, r *http.Request) {
	id, action := r.PathValue("id"), r.PathValue("action")
	if !serviceIDRe.MatchString(id) {
		writeServiceJSON(w, http.StatusNotFound, map[string]string{"error": "not a module id"})
		return
	}
	found, err := app.serviceAction(id, action)
	switch {
	case !found:
		writeServiceJSON(w, http.StatusNotFound, map[string]string{"error": "unknown action " + action})
		return
	case errors.Is(err, errNoService):
		writeServiceJSON(w, http.StatusNotFound, map[string]string{"error": err.Error()})
		return
	case err != nil:
		writeServiceJSON(w, http.StatusConflict, map[string]string{"error": err.Error()})
		return
	}
	app.logger.Info("service action", "id", id, "action", action)
	info, _ := app.services.Info(id)
	writeServiceJSON(w, http.StatusOK, info)
}

func writeServiceJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	json.NewEncoder(w).Encode(v)
}

// handleModuleServiceAction is the module page's Enable, Disable and Restart.
func (app *App) handleModuleServiceAction(w http.ResponseWriter, r *http.Request) {
	id, action := r.PathValue("id"), r.PathValue("action")
	if !serviceIDRe.MatchString(id) {
		http.NotFound(w, r)
		return
	}
	found, err := app.serviceAction(id, action)
	dest := "/modules/" + url.PathEscape(id) + "?flash="
	switch {
	case !found:
		http.NotFound(w, r)
		return
	case err != nil:
		http.Redirect(w, r, dest+url.QueryEscape("Service "+action+" failed: "+err.Error())+
			"&flash_type="+flashError, http.StatusSeeOther)
		return
	}
	app.logger.Info("service action", "id", id, "action", action)
	msg := map[string]string{
		"enable":  "Service enabled",
		"disable": "Service disabled",
		"restart": "Service restarted",
	}[action]
	http.Redirect(w, r, dest+url.QueryEscape(msg)+"&flash_type="+flashSuccess, http.StatusSeeOther)
}

// serviceLogLines is how much of a service's log the module page shows.
const serviceLogLines = 50

// moduleServiceData fills the module page's "Background service" section.
// Nothing is added for a module without a service.
func (app *App) moduleServiceData(id string, data map[string]any) {
	info, ok := app.services.Info(id)
	if !ok {
		return
	}
	data["Service"] = info
	if p := app.services.logPath(id); p != "" {
		data["ServiceLog"] = tailLines(p, serviceLogLines)
	}
}
