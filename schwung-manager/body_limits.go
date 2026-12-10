// schwung-manager/body_limits.go
package main

import (
	"net/http"
	"strings"
)

// multipartMemory is how much of a multipart upload is held in memory; the
// rest goes to a temp file in os.TempDir(), which main() sets to
// /data/UserData/schwung/.tmp (the device's /tmp is on the full root FS).
const multipartMemory = 1 << 20

const (
	defaultBodyLimit = 1 << 20   // forms, JSON
	tarballBodyLimit = 512 << 20 // a module tarball
	uploadBodyLimit  = 4 << 30   // files and module assets: sound fonts, samples, ROMs
)

// requestBodyLimit is the largest body a route takes. Only the routes that
// take uploads get more than the default.
func requestBodyLimit(r *http.Request) int64 {
	p := r.URL.Path
	switch {
	case p == "/files/upload":
		return uploadBodyLimit
	case strings.HasPrefix(p, "/modules/") && (strings.HasSuffix(p, "/assets/upload") ||
		strings.Contains(p, "/assets/upload/")):
		return uploadBodyLimit
	case p == "/modules/install-custom":
		return tarballBodyLimit
	}
	return defaultBodyLimit
}

// limitBodies refuses a body over the route's limit with 413 when its length
// is declared, and caps it when it is not.
func limitBodies(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		limit := requestBodyLimit(r)
		if r.ContentLength > limit {
			http.Error(w, "Request body too large", http.StatusRequestEntityTooLarge)
			return
		}
		if r.Body != nil {
			r.Body = http.MaxBytesReader(w, r.Body, limit)
		}
		next.ServeHTTP(w, r)
	})
}
