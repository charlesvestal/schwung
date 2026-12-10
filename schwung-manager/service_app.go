// schwung-manager/service_app.go
//
// Module services as the rest of the manager sees them: install messages, the
// JSON API, and the module page's section.
package main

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
