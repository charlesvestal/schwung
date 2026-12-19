package main

import (
	"context"
	"embed"
	"encoding/json"
	"flag"
	"fmt"
	"hash/crc32"
	"html/template"
	"io"
	"io/fs"
	"log"
	"log/slog"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/charlesvestal/schwung/schwung-manager/middleware"
)

// ---------------------------------------------------------------------------
// Embedded assets
// ---------------------------------------------------------------------------

//go:embed all:templates
var templatesFS embed.FS

//go:embed static/*
var staticFS embed.FS

// ---------------------------------------------------------------------------
// Domain types
// ---------------------------------------------------------------------------

// CatalogModule describes one entry in the remote module catalog.
type CatalogModule struct {
	ID            string `json:"id"`
	Name          string `json:"name"`
	Description   string `json:"description"`
	Author        string `json:"author"`
	ComponentType string `json:"component_type"`
	// Subcategory is the second categorisation axis: exactly one per module,
	// from the vocabulary in the catalog's Taxonomy block. ComponentType still
	// decides menu placement and install path; this only drives filtering.
	Subcategory string `json:"subcategory,omitempty"`
	// Tags are open, cross-cutting facets. Some are derived by CI from other
	// catalog fields (needs-assets from Requires) and must not be hand-edited.
	Tags          []string `json:"tags,omitempty"`
	GithubRepo    string   `json:"github_repo"`
	DefaultBranch string   `json:"default_branch"`
	AssetName     string   `json:"asset_name"`
	MinHostVer    string   `json:"min_host_version"`
	Requires      string   `json:"requires,omitempty"`
	// RequiresModules names other catalog modules this one cannot work without.
	//
	// Distinct from Requires, which is PROSE shown to the user about external
	// assets it cannot fetch for them (ROMs, soundfonts). This is a list of ids
	// the manager can and does act on: they are installed with the module and
	// refused for uninstall while something still needs them.
	RequiresModules []string `json:"requires_modules,omitempty"`
}

// CatalogHost describes the host entry in the catalog.
//
// Channels is the optional beta/stable extension for the host itself
// (see module_channel.go). Old catalogs that only set the top-level
// LatestVersion/DownloadURL still resolve as stable — the field is
// strictly additive.
type CatalogHost struct {
	Name           string      `json:"name"`
	GithubRepo     string      `json:"github_repo"`
	AssetName      string      `json:"asset_name"`
	LatestVersion  string      `json:"latest_version"`
	DownloadURL    string      `json:"download_url"`
	MinHostVersion string      `json:"min_host_version"`
	Channels       *ChannelSet `json:"channels,omitempty"`
}

// hostResolveForChannel picks the host version + download URL for a
// given channel. Same rules as resolveReleaseForChannel: stable users
// see channels.stable (fallback to top-level), beta users see
// channels.beta only when it is strictly newer than stable. Returns
// which channel actually served the request so the UI can badge the
// upgrade button when the offered build is a beta.
func hostResolveForChannel(h CatalogHost, want string) (version, downloadURL, served string) {
	// Reuse the module resolver by projecting the CatalogHost onto a
	// ReleaseJSON. This keeps the two channel rules literally the same
	// code path, so host and modules cannot drift.
	rel := ReleaseJSON{
		Version:     h.LatestVersion,
		DownloadURL: h.DownloadURL,
		Channels:    h.Channels,
	}
	entry, servedCh := resolveReleaseForChannel(rel, want)
	return entry.Version, entry.DownloadURL, servedCh
}

// CatalogTaxonomy is the vocabulary, embedded in the catalog so a single fetch
// carries display labels. Generated from taxonomy.json in the schwung repo by
// tools/catalog/sync_taxonomy.mjs; never edited here.
type CatalogTaxonomy struct {
	Version       int                             `json:"taxonomy_version"`
	Subcategories map[string][]CatalogSubcategory `json:"subcategories"`
	Tags          []string                        `json:"tags"`
}

// CatalogSubcategory is one vocabulary entry: the slug stored on a module, and
// the label shown to a person.
type CatalogSubcategory struct {
	ID    string `json:"id"`
	Label string `json:"label"`
}

// Catalog is the top-level catalog structure.
type Catalog struct {
	CatalogVersion int               `json:"catalog_version"`
	Host           CatalogHost       `json:"host"`
	Modules        []CatalogModule   `json:"modules"`
	Platforms      []CatalogPlatform `json:"platforms,omitempty"`
	Taxonomy       CatalogTaxonomy   `json:"taxonomy"`
}

// subcategoryLabelFor resolves a slug to its display label using the catalog's
// own embedded vocabulary.
//
// An unknown slug returns ITSELF, never "". A blank badge is indistinguishable
// from a module that has no subcategory at all, and "this module was never
// categorised" is exactly the state this axis exists to make visible.
func subcategoryLabelFor(tax CatalogTaxonomy, componentType, id string) string {
	if id == "" {
		return ""
	}
	for _, sc := range tax.Subcategories[componentType] {
		if sc.ID == id {
			return sc.Label
		}
	}
	return id
}

// CatalogPlatform is a boot target with no module in it: an alternative
// platform that wants the manager's install plumbing. It has no
// component_type because it is never loaded by the Schwung host — it replaces
// it at boot.
type CatalogPlatform struct {
	ID            string `json:"id"`
	Name          string `json:"name"`
	Description   string `json:"description"`
	Author        string `json:"author"`
	GithubRepo    string `json:"github_repo"`
	DefaultBranch string `json:"default_branch"`
	AssetName     string `json:"asset_name"`
	MinHostVer    string `json:"min_host_version"`
	Requires      string `json:"requires,omitempty"`
}

// ModuleAssets describes user-uploadable assets for a module.
type ModuleAssets struct {
	Path         string        `json:"path"`
	Label        string        `json:"label"`
	Extensions   []string      `json:"extensions"`
	Description  string        `json:"description"`
	Hint         string        `json:"hint"`
	HintURL      string        `json:"hint_url,omitempty"`
	HintURLLabel string        `json:"hint_url_label,omitempty"`
	Optional     bool          `json:"optional"`
	AllowFolders bool          `json:"allowFolders,omitempty"`
	Files        []AssetFile   `json:"files,omitempty"`
	Folders      []AssetFolder `json:"folders,omitempty"`
}

// AssetFile describes a specific expected file within a module's assets.
type AssetFile struct {
	Filename string `json:"filename"`
	Label    string `json:"label"`
	Size     int64  `json:"size"`
	Required bool   `json:"required"`
	CRC32    string `json:"crc32,omitempty"`
}

// AssetFolder describes an expected folder within a module's assets.
type AssetFolder struct {
	Path        string   `json:"path"`
	Label       string   `json:"label"`
	Description string   `json:"description"`
	Extensions  []string `json:"extensions"`
	Required    bool     `json:"required"`
}

// AssetFileStatus is the validation result for a single asset file.
type AssetFileStatus struct {
	AssetFile
	Present    bool
	SizeMatch  bool
	CRCMatch   *bool
	ActualSize int64
	ActualCRC  string
}

// AssetFolderStatus is the validation result for a single asset folder.
type AssetFolderStatus struct {
	AssetFolder
	Exists    bool
	FileCount int
}

// InstalledModule is read from a module.json on disk.
type InstalledModule struct {
	ID            string          `json:"id"`
	Name          string          `json:"name"`
	Version       string          `json:"version"`
	ComponentType string          `json:"component_type"`
	Description   string          `json:"description"`
	Author        string          `json:"author"`
	Assets        []ModuleAssets  `json:"-"` // custom unmarshal: single object or array
	RawAssets     json.RawMessage `json:"assets,omitempty"`
}

// UnmarshalAssets parses the raw assets field into the Assets slice.
// Supports both a single object (backward compat) and an array.
func (m *InstalledModule) UnmarshalAssets() {
	if len(m.RawAssets) == 0 {
		return
	}
	// Try array first
	var arr []ModuleAssets
	if json.Unmarshal(m.RawAssets, &arr) == nil {
		m.Assets = arr
		return
	}
	// Fall back to single object
	var single ModuleAssets
	if json.Unmarshal(m.RawAssets, &single) == nil {
		m.Assets = []ModuleAssets{single}
	}
}

// SettingsSection describes a section of settings from settings-schema.json.
type SettingsSection struct {
	ID    string         `json:"id"`
	Label string         `json:"label"`
	Items []SettingsItem `json:"items"`
}

// SettingsItem describes a single setting within a section.
//
// The core Schwung settings schema (shared/settings-schema.json) uses a
// subset of these fields (key/label/type/options/values/min/max/step).
// Per-module schemas (modules/<...>/<id>/settings-schema.json) may
// additionally declare Default, DefaultSource, Rows, Help, HelpUrl for
// richer rendering of password/textarea/string fields.
type SettingsItem struct {
	Key     string   `json:"key"`
	Label   string   `json:"label"`
	Type    string   `json:"type"`
	Options []string `json:"options,omitempty"`
	Values  []any    `json:"values,omitempty"`
	Min     float64  `json:"min,omitempty"`
	Max     float64  `json:"max,omitempty"`
	Step    float64  `json:"step,omitempty"`
	Default any      `json:"default,omitempty"`
	// DefaultSource is a file path relative to the module's install
	// directory whose contents are used as the default value for a
	// string/textarea field when no value has been saved. Lets a module
	// ship a long default (e.g. an LLM system prompt) as a plain text
	// file rather than inlining it in JSON. Ignored for core schema.
	DefaultSource string `json:"default_source,omitempty"`
	// Rows hints the rendered row count for textarea fields.
	Rows int `json:"rows,omitempty"`
	// Help is optional prose rendered below the input (e.g. "get a free
	// API key at <url>"). Plain text; HelpUrl renders as a clickable
	// link after the Help text.
	Help    string `json:"help,omitempty"`
	HelpUrl string `json:"help_url,omitempty"`
}

// HelpNode represents a node in the help content tree.
type HelpNode struct {
	Title    string     `json:"title"`
	Lines    []string   `json:"lines,omitempty"`
	Children []HelpNode `json:"children,omitempty"`
}

// HelpContent is the top-level structure of help_content.json.
type HelpContent struct {
	Sections []HelpNode `json:"sections"`
}

// FileEntry represents a file or directory for the file browser.
type FileEntry struct {
	Name    string
	Path    string
	IsDir   bool
	Size    int64
	ModTime time.Time
}

// ---------------------------------------------------------------------------
// Services
// ---------------------------------------------------------------------------

// FileService provides safe filesystem operations.
type FileService struct {
	AllowedRoots []string
}

func (s *FileService) validate(path string) (string, error) {
	return middleware.ValidatePath(path, s.AllowedRoots)
}

// ListDir returns entries in the given directory.
func (s *FileService) ListDir(dir string) ([]FileEntry, error) {
	clean, err := s.validate(dir)
	if err != nil {
		return nil, err
	}
	entries, err := os.ReadDir(clean)
	if err != nil {
		return nil, err
	}
	var result []FileEntry
	for _, e := range entries {
		info, err := e.Info()
		if err != nil {
			continue
		}
		result = append(result, FileEntry{
			Name:    e.Name(),
			Path:    filepath.Join(clean, e.Name()),
			IsDir:   e.IsDir(),
			Size:    info.Size(),
			ModTime: info.ModTime(),
		})
	}
	// Directories first, then alphabetical.
	sort.Slice(result, func(i, j int) bool {
		if result[i].IsDir != result[j].IsDir {
			return result[i].IsDir
		}
		return strings.ToLower(result[i].Name) < strings.ToLower(result[j].Name)
	})
	return result, nil
}

// ReleaseMeta holds release dates for a module.
//
// Channels is the optional per-channel version snapshot the catalog-site
// generator produces so the Store UI can show what's on each channel
// WITHOUT round-tripping each module's release.json at page-render time.
// Old metadata files without a channels field still work — the UI
// treats Version as the stable version and skips the beta hints.
type ReleaseMeta struct {
	FirstRelease string      `json:"first_release"`
	LastUpdated  string      `json:"last_updated"`
	Version      string      `json:"version"`
	Channels     *ChannelSet `json:"channels,omitempty"`
	// Releases is every release the generator could see, oldest first,
	// each with a FULL published_at timestamp. It is what lets update
	// detection order two versions by when they were published rather
	// than by parsing their names. Absent on metadata written before
	// that landed (including a stale copy in manager-cache/), which is
	// why every reader falls back to the version compare.
	Releases []ReleaseRef `json:"releases,omitempty"`
}

// ReleaseRef is one published release: the tag, when it went out, and
// whether its author marked it a prerelease.
type ReleaseRef struct {
	Tag         string `json:"tag"`
	PublishedAt string `json:"published_at"`
	Prerelease  bool   `json:"prerelease"`
}

// CatalogService fetches and caches the remote module catalog.
//
// Cache layers: in-memory (5min TTL) and on-disk (last-known-good, no TTL).
// The disk cache lets the manager render — and let users remove/repair
// installed modules — when the network is down or GitHub Pages is flaky.
type CatalogService struct {
	URL     string
	MetaURL string // release-metadata.json; overridable so the update
	//        // logic can be exercised against a fixture
	CacheDir string // root directory for persisted cache files

	// mu guards every mutable field below. net/http serves each request on
	// its own goroutine and any handler may reach for the catalog, so the
	// cache was being written by one request while another read it.
	//
	// It is held across the network fetch rather than only around the
	// assignment. That serialises concurrent misses, which is the point:
	// the second caller wants the answer the first is already fetching,
	// not a second request for it.
	mu          sync.Mutex
	catalog     *Catalog
	releaseMeta map[string]ReleaseMeta
	fetched     time.Time
	client      *http.Client

	// Provenance of the catalog currently held, reported by Status().
	// servedAt is when the held copy was OBTAINED -- the fetch time for a
	// network copy, the cache file's mtime for a disk one -- and live says
	// whether the last fetch ATTEMPT reached the network. A caller cannot
	// derive either from the (catalog, error) pair: a served disk cache
	// comes back with a non-nil catalog, and every page that renders it
	// without saying so presents month-old data as today's.
	servedAt time.Time
	live     bool
}

// CatalogStatus describes where the catalog a caller was just handed came
// from. Live=false with a non-zero At is the offline case: we are serving
// the last-known-good copy from disk and it is At old.
type CatalogStatus struct {
	Live bool
	At   time.Time
}

// defaultReleaseMetaURL is where the catalog site publishes the release
// snapshot. It is a var behind a flag rather than a const because update
// detection now reads publish DATES out of this file, and a hardcoded
// production URL makes that logic impossible to exercise end to end
// without touching live data. Mirrors -catalog-url, which exists for
// the same reason.
const defaultReleaseMetaURL = "https://charlesvestal.github.io/schwung-catalog-site/data/release-metadata.json"

func NewCatalogService(url, metaURL, cacheDir string) *CatalogService {
	cs := &CatalogService{
		URL:      url,
		MetaURL:  metaURL,
		CacheDir: cacheDir,
		client:   &http.Client{Timeout: 15 * time.Second},
	}
	cs.loadFromDisk()
	return cs
}

func (cs *CatalogService) catalogCachePath() string {
	if cs.CacheDir == "" {
		return ""
	}
	return filepath.Join(cs.CacheDir, "manager-cache", "catalog.json")
}

func (cs *CatalogService) metaCachePath() string {
	if cs.CacheDir == "" {
		return ""
	}
	return filepath.Join(cs.CacheDir, "manager-cache", "release-metadata.json")
}

// loadFromDisk seeds the cache from the last-known-good files. It takes no
// lock because NewCatalogService calls it before the service is published
// to any handler -- and it must stay that way: fetch() holds mu across its
// whole body, so a reload called from there would deadlock.
func (cs *CatalogService) loadFromDisk() {
	if p := cs.catalogCachePath(); p != "" {
		if data, err := os.ReadFile(p); err == nil {
			var cat Catalog
			if json.Unmarshal(data, &cat) == nil {
				cs.catalog = &cat
				// The file's mtime is the only record of when this copy
				// was current; the catalog itself carries no timestamp.
				if fi, err := os.Stat(p); err == nil {
					cs.servedAt = fi.ModTime()
				}
			}
		}
	}
	if p := cs.metaCachePath(); p != "" {
		if data, err := os.ReadFile(p); err == nil {
			var meta map[string]ReleaseMeta
			if json.Unmarshal(data, &meta) == nil {
				cs.releaseMeta = meta
			}
		}
	}
}

func (cs *CatalogService) saveToDisk(path string, v any) {
	if path == "" {
		return
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return
	}
	data, err := json.Marshal(v)
	if err != nil {
		return
	}
	_ = os.WriteFile(path, data, 0o644)
}

// Fetch retrieves the catalog, caching for 5 minutes in memory.
// On HTTP/decode failure it returns the last-known catalog (from memory or
// disk) along with the error, so callers can render a usable page when the
// network is unavailable.
func (cs *CatalogService) Fetch() (*Catalog, error) {
	return cs.fetch(false)
}

// Refresh fetches past the in-memory TTL, for a user who ASKED whether
// there is an update.
//
// "Check for Update" went through Fetch, so within five minutes of any
// other page's fetch it reported the cached answer as though it had just
// looked -- including the "up to date" that a user who had been told to
// fix their network was pressing the button to disprove. The button is the
// one place in the manager where the TTL is exactly wrong: its whole
// purpose is to go and ask.
func (cs *CatalogService) Refresh() (*Catalog, error) {
	return cs.fetch(true)
}

func (cs *CatalogService) fetch(force bool) (*Catalog, error) {
	cs.mu.Lock()
	defer cs.mu.Unlock()
	if !force && cs.catalog != nil && time.Since(cs.fetched) < 5*time.Minute {
		return cs.catalog, nil
	}
	resp, err := cs.client.Get(cs.URL)
	if err != nil {
		cs.live = false
		return cs.catalog, fmt.Errorf("fetching catalog: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		cs.live = false
		return cs.catalog, fmt.Errorf("catalog returned %d", resp.StatusCode)
	}
	var cat Catalog
	if err := json.NewDecoder(resp.Body).Decode(&cat); err != nil {
		cs.live = false
		return cs.catalog, fmt.Errorf("decoding catalog: %w", err)
	}
	cs.catalog = &cat
	cs.fetched = time.Now()
	cs.servedAt = cs.fetched
	cs.live = true
	cs.saveToDisk(cs.catalogCachePath(), &cat)

	// Fetch release metadata (best-effort, don't fail if unavailable).
	metaURL := cs.MetaURL
	if metaURL == "" {
		metaURL = defaultReleaseMetaURL
	}
	if metaResp, err := cs.client.Get(metaURL); err == nil {
		defer metaResp.Body.Close()
		if metaResp.StatusCode == http.StatusOK {
			var meta map[string]ReleaseMeta
			if json.NewDecoder(metaResp.Body).Decode(&meta) == nil {
				cs.releaseMeta = meta
				cs.saveToDisk(cs.metaCachePath(), meta)
			}
		}
	}

	return cs.catalog, nil
}

// Status reports the provenance of the catalog Fetch last returned.
//
// Fetch's TTL early-return does not touch either field, so a status
// reflects the last real ATTEMPT rather than the last call.
func (cs *CatalogService) Status() CatalogStatus {
	cs.mu.Lock()
	defer cs.mu.Unlock()
	return CatalogStatus{Live: cs.live, At: cs.servedAt}
}

// GetReleaseMeta returns cached release metadata.
//
// The map is returned by reference, which is safe only because a refresh
// REPLACES it with a freshly decoded one rather than writing into the map
// a caller is holding. Keep it that way: mutating in place would race a
// handler mid-iteration.
func (cs *CatalogService) GetReleaseMeta() map[string]ReleaseMeta {
	cs.mu.Lock()
	defer cs.mu.Unlock()
	if cs.releaseMeta == nil {
		return map[string]ReleaseMeta{}
	}
	return cs.releaseMeta
}

// ---------------------------------------------------------------------------
// Installed module discovery
// ---------------------------------------------------------------------------

func discoverInstalledModules(base string) map[string]InstalledModule {
	installed := make(map[string]InstalledModule)
	// Walk known category dirs and the root modules dir.
	dirs := moduleInstallDirs(base)
	for _, dir := range dirs {
		entries, err := os.ReadDir(dir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			mj := filepath.Join(dir, e.Name(), "module.json")
			data, err := os.ReadFile(mj)
			if err != nil {
				continue
			}
			var m InstalledModule
			if json.Unmarshal(data, &m) == nil && m.ID != "" {
				m.UnmarshalAssets()
				// Fall back to capabilities.component_type if top-level is empty.
				if m.ComponentType == "" {
					var raw map[string]any
					if json.Unmarshal(data, &raw) == nil {
						if caps, ok := raw["capabilities"].(map[string]any); ok {
							if ct, ok := caps["component_type"].(string); ok {
								m.ComponentType = ct
							}
						}
					}
				}
				installed[m.ID] = m
			}
		}
	}
	return installed
}

// ---------------------------------------------------------------------------
// Template helpers
// ---------------------------------------------------------------------------

var funcMap = template.FuncMap{
	// needsRepair returns true when the device needs a one-time root
	// repair: either the boot entrypoint can't self-heal (bootstrapNeeded)
	// or the live /usr/lib shim is out of date vs the installed payload
	// (shimStale — the actual blank-slots / can't-load symptom). base.html
	// renders the repair banner on every page so affected users see what
	// to do (SSH command + GUI installer). 30s cache.
	"needsRepair": repairNeeded,
	"dict": func(pairs ...any) map[string]any {
		m := make(map[string]any, len(pairs)/2)
		for i := 0; i+1 < len(pairs); i += 2 {
			key, _ := pairs[i].(string)
			m[key] = pairs[i+1]
		}
		return m
	},
	"formatBytes": func(b int64) string {
		const unit = 1024
		if b < unit {
			return fmt.Sprintf("%d B", b)
		}
		div, exp := int64(unit), 0
		for n := b / unit; n >= unit; n /= unit {
			div *= unit
			exp++
		}
		return fmt.Sprintf("%.1f %cB", float64(b)/float64(div), "KMGTPE"[exp])
	},
	"formatTime": func(t time.Time) string {
		if t.IsZero() {
			return "-"
		}
		return t.Format("2006-01-02 15:04")
	},
	"categoryLabel": func(ct string) string {
		labels := map[string]string{
			"sound_generator": "Sound Generator",
			"audio_fx":        "Audio FX",
			"midi_fx":         "MIDI FX",
			"utility":         "Utility",
			"overtake":        "Overtake",
			"tool":            "Tool",
			"system":          "System",
			"featured":        "Featured",
		}
		if l, ok := labels[ct]; ok {
			return l
		}
		return ct
	},
	"subcategoryLabel": subcategoryLabelFor,
	"isInstalled": func(id string, installed map[string]InstalledModule) bool {
		_, ok := installed[id]
		return ok
	},
	"releaseMeta": func(id string, meta map[string]ReleaseMeta) ReleaseMeta {
		return meta[id]
	},
	"versionStr": func(v string) string {
		if v == "" {
			return ""
		}
		if !strings.HasPrefix(v, "v") {
			return "v" + v
		}
		return v
	},
	"releaseURL": func(repo, version string) string {
		if repo == "" || version == "" {
			return ""
		}
		if !strings.HasPrefix(version, "v") {
			version = "v" + version
		}
		return "https://github.com/" + repo + "/releases/tag/" + version
	},
	"settingValue": func(key string, values map[string]any) any {
		if v, ok := values[key]; ok {
			return v
		}
		return ""
	},
	"settingChecked": func(key string, values map[string]any) bool {
		v, ok := values[key]
		if !ok {
			return false
		}
		switch b := v.(type) {
		case bool:
			return b
		case float64:
			return b != 0
		default:
			return false
		}
	},
	"enumOptions": func(item SettingsItem) []map[string]any {
		var result []map[string]any
		for i, opt := range item.Options {
			var val any
			if i < len(item.Values) {
				val = item.Values[i]
			} else {
				val = opt
			}
			result = append(result, map[string]any{"Label": opt, "Value": val})
		}
		return result
	},
	"settingSelected": func(optVal any, key string, values map[string]any) bool {
		cur, ok := values[key]
		if !ok {
			return false
		}
		// Compare as strings for robustness (JSON numbers are float64).
		return fmt.Sprint(optVal) == fmt.Sprint(cur)
	},
	"joinHelpLines": func(lines []string) template.HTML {
		// Join OLED-width lines into paragraphs for web display.
		// Blank lines become paragraph breaks.
		var paragraphs []string
		var current []string
		for _, line := range lines {
			if line == "" {
				if len(current) > 0 {
					paragraphs = append(paragraphs, strings.Join(current, " "))
					current = nil
				}
			} else {
				current = append(current, strings.TrimRight(line, " "))
			}
		}
		if len(current) > 0 {
			paragraphs = append(paragraphs, strings.Join(current, " "))
		}
		var sb strings.Builder
		for _, p := range paragraphs {
			sb.WriteString("<p>")
			sb.WriteString(template.HTMLEscapeString(p))
			sb.WriteString("</p>\n")
		}
		return template.HTML(sb.String())
	},
	"hasUpdate": func(id string, installed map[string]InstalledModule, meta map[string]ReleaseMeta, channel string) bool {
		inst, ok := installed[id]
		if !ok {
			return false
		}
		rm := meta[id]
		v := channelVersion(rm, channel)
		if v == "" {
			return false // Can't tell — don't show update button
		}
		return updateAvailable(rm, v, inst.Version)
	},
	// channelVersion returns the version string of the release the
	// user's current channel would install. Empty when metadata has
	// nothing to say about this module.
	"channelVersion": func(rm ReleaseMeta, channel string) string {
		return channelVersion(rm, channel)
	},
	// channelIsBeta reports whether the version channelVersion would
	// return comes from the beta channel (rather than falling back to
	// stable). Used to tag versions in the UI.
	"channelIsBeta": func(rm ReleaseMeta, channel string) bool {
		if channel != ChannelBeta || rm.Channels == nil || rm.Channels.Beta == nil {
			return false
		}
		beta := rm.Channels.Beta.Version
		stable := channelStableVersion(rm)
		return beta != "" && versionNewer(beta, stable)
	},
	// installedIsBeta reports whether the version currently INSTALLED
	// was published as a prerelease, so the installed list can say
	// "you are running a beta build" — a fact that otherwise appears
	// nowhere on the page.
	"installedIsBeta": func(rm ReleaseMeta, version string) bool {
		return installedIsPrerelease(rm, version)
	},
	// betaTeaser returns the beta version string when the user is on
	// stable, the module publishes a beta, and that beta is newer than
	// what stable would offer. Empty otherwise. Callers use this to
	// nudge users toward opting in without popping a modal.
	"betaTeaser": func(rm ReleaseMeta, channel string) string {
		if channel == ChannelBeta {
			return ""
		}
		if rm.Channels == nil || rm.Channels.Beta == nil {
			return ""
		}
		beta := rm.Channels.Beta.Version
		if beta == "" {
			return ""
		}
		if !versionNewer(beta, channelStableVersion(rm)) {
			return ""
		}
		return beta
	},
	"humanSize": func(b int64) string {
		const unit = 1024
		if b < unit {
			return fmt.Sprintf("%d B", b)
		}
		div, exp := int64(unit), 0
		for n := b / unit; n >= unit; n /= unit {
			div *= unit
			exp++
		}
		return fmt.Sprintf("%.0f %cB", float64(b)/float64(div), "KMGTPE"[exp])
	},
	"derefBool": func(b *bool) bool {
		if b == nil {
			return true
		}
		return *b
	},
}

// validateAssets checks the presence and integrity of declared asset files and folders.
func validateAssets(assetsDir string, assets *ModuleAssets) ([]AssetFileStatus, []AssetFolderStatus) {
	var fileStatuses []AssetFileStatus
	for _, f := range assets.Files {
		status := AssetFileStatus{AssetFile: f}
		path := filepath.Join(assetsDir, f.Filename)
		info, err := os.Stat(path)
		if err == nil && !info.IsDir() {
			status.Present = true
			status.ActualSize = info.Size()
			status.SizeMatch = (f.Size == 0 || info.Size() == f.Size)
			if f.CRC32 != "" {
				data, err := os.ReadFile(path)
				if err == nil {
					actual := fmt.Sprintf("%08X", crc32.ChecksumIEEE(data))
					status.ActualCRC = actual
					match := strings.EqualFold(actual, f.CRC32)
					status.CRCMatch = &match
				}
			}
		}
		fileStatuses = append(fileStatuses, status)
	}

	var folderStatuses []AssetFolderStatus
	for _, f := range assets.Folders {
		status := AssetFolderStatus{AssetFolder: f}
		dir := filepath.Join(assetsDir, f.Path)
		entries, err := os.ReadDir(dir)
		if err == nil {
			status.Exists = true
			for _, e := range entries {
				if e.IsDir() {
					continue
				}
				if len(f.Extensions) == 0 {
					status.FileCount++
					continue
				}
				ext := strings.ToLower(filepath.Ext(e.Name()))
				for _, allowed := range f.Extensions {
					if strings.EqualFold(ext, allowed) {
						status.FileCount++
						break
					}
				}
			}
		}
		folderStatuses = append(folderStatuses, status)
	}

	return fileStatuses, folderStatuses
}

// templateMap maps page template names to their parsed template sets.
// hostVersionString returns the trimmed contents of host/version.txt, or
// "" if the file is unreadable. Used by compat checks that need to fail
// open on dev builds where the version file may be missing.
func (app *App) hostVersionString() string {
	b, err := os.ReadFile(filepath.Join(app.basePath, "host", "version.txt"))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(b))
}

// checkHostCompat returns an error if minVersion is set and is newer
// than the installed host version. A missing/unreadable host version
// is treated as compatible — refusing installs when version.txt can't
// be read would brick recovery on broken setups.
//
// That fallback stays, but it is no longer silent. A module declaring a
// min_host_version installs unchecked on any device where host/version.txt
// is missing, and then misbehaves in whatever way its unmet requirement
// implies — which reads as a bug in the module, not as a skipped check.
// One line in the log is the difference between diagnosing that in a minute
// and not at all.
func (app *App) checkHostCompat(minVersion string) error {
	if minVersion == "" {
		return nil
	}
	hostVersion := app.hostVersionString()
	if hostVersion == "" || hostVersion == "unknown" {
		app.logger.Warn("host version unknown; installing without checking the module's minimum",
			"min_host_version", minVersion,
			"version_file", filepath.Join(app.basePath, "host", "version.txt"))
		return nil
	}
	if isNewerSemver(minVersion, hostVersion) {
		return fmt.Errorf("requires host %s or later (installed: %s)", minVersion, hostVersion)
	}
	return nil
}

// isNewerSemver returns true if `latest` is a newer version than `current`.
// Handles v-prefixed versions. Returns false if versions are equal or
// latest is older (avoids phantom upgrade prompts from stale metadata).
func isNewerSemver(latest, current string) bool {
	latest = strings.TrimPrefix(latest, "v")
	current = strings.TrimPrefix(current, "v")
	if latest == current {
		return false
	}
	lp := strings.Split(latest, ".")
	cp := strings.Split(current, ".")
	for i := 0; i < len(lp) && i < len(cp); i++ {
		l, _ := strconv.Atoi(lp[i])
		c, _ := strconv.Atoi(cp[i])
		if l > c {
			return true
		}
		if l < c {
			return false
		}
	}
	return len(lp) > len(cp)
}

// hostOfferIsUpdate answers whether the catalog's offered host version is
// worth showing as an update over what is installed.
//
// This was a bare `offered != installed` at both call sites, which is not a
// version comparison: the catalog is served from an untimed on-disk cache
// whenever the network fetch fails, so a device that had cached the catalog
// before 2026-08-31 -- when host latest_version was still 1.0.0 -- rendered
// "1.0.0 available" against an installed 1.4.0, with an Upgrade button
// pointing at the v1.0.0 tarball. An offered DOWNGRADE presented as an
// update, on stale data, with one click between the user and it.
//
// Modules never had this: they resolve through updateAvailable(), which
// dates the releases and falls back to versionNewer. This is the host
// arriving at the same rule.
//
// An installed version we cannot parse ("unknown", from a missing or
// unreadable version.txt) still offers the update -- versionNewer reads its
// components as 0, so anything beats it. That preserves the old behaviour
// for the one case where refusing to offer would strand a device with no
// way to name what it is running.
// humanizeAge renders a catalog cache age for the offline notice. Coarse
// on purpose: the reader's question is "is this data from today or from
// weeks ago", and a stale cache is only ever wrong about a release.
func humanizeAge(d time.Duration) string {
	switch {
	case d < time.Minute:
		return "just now"
	case d < time.Hour:
		return pluralAge(int(d.Minutes()), "minute")
	case d < 24*time.Hour:
		return pluralAge(int(d.Hours()), "hour")
	default:
		return pluralAge(int(d.Hours())/24, "day")
	}
}

func pluralAge(n int, unit string) string {
	if n == 1 {
		return "1 " + unit + " ago"
	}
	return fmt.Sprintf("%d %ss ago", n, unit)
}

func hostOfferIsUpdate(offered, installed string) bool {
	if offered == "" || installed == "" {
		return false
	}
	return versionNewer(offered, installed)
}

type templateMap map[string]*template.Template

func loadTemplates() (templateMap, error) {
	// Parse shared templates (base layout + partials).
	base, err := template.New("").Funcs(funcMap).ParseFS(templatesFS,
		"templates/base.html",
		"templates/partials/*.html",
	)
	if err != nil {
		return nil, fmt.Errorf("parsing base templates: %w", err)
	}

	// Each page template gets its own clone so "content"/"title" blocks
	// don't collide across pages.
	pages := []string{
		"templates/modules.html",
		"templates/module_detail.html",
		"templates/files.html",
		"templates/config.html",
		"templates/system.html",
		"templates/system_cpu.html",
		"templates/controls.html",
		"templates/set_pages.html",
		"templates/install.html",
		"templates/help.html",
		"templates/remote_ui.html",
		"templates/download.html",
		"templates/repair.html",
		"templates/boot.html",
		"templates/platforms.html",
		"templates/install_custom_choose.html",
	}

	m := make(templateMap, len(pages))
	for _, page := range pages {
		clone, err := base.Clone()
		if err != nil {
			return nil, fmt.Errorf("cloning base for %s: %w", page, err)
		}
		t, err := clone.ParseFS(templatesFS, page)
		if err != nil {
			return nil, fmt.Errorf("parsing %s: %w", page, err)
		}
		// Key by short name for convenience in render() calls.
		// ParseFS names the template by its full path within the FS,
		// so we store both the short name and the full FS path.
		short := filepath.Base(page)
		m[short] = t
	}
	// Standalone pages have their own full HTML and no site navigation, so
	// they are not cloned from the base layout. The login page is one: a
	// visitor who is not signed in must not see links into the manager.
	for _, page := range []string{"templates/login.html"} {
		t, err := template.New("").Funcs(funcMap).ParseFS(templatesFS, page)
		if err != nil {
			return nil, fmt.Errorf("parsing %s: %w", page, err)
		}
		m[filepath.Base(page)] = t
	}

	return m, nil
}

// ---------------------------------------------------------------------------
// App holds shared dependencies.
// ---------------------------------------------------------------------------

type downloadJob struct {
	ID      string `json:"job_id"`
	State   string `json:"state"`             // "downloading", "done", "error"
	Message string `json:"message,omitempty"` // progress detail
	Title   string `json:"title,omitempty"`   // resolved title
	Path    string `json:"path,omitempty"`
	Error   string `json:"error,omitempty"`
}

type App struct {
	tmpl          templateMap
	fileSvc       *FileService
	catalogSvc    *CatalogService
	channelPref   *ChannelPref
	basePath      string // e.g. /data/UserData/schwung
	logger        *slog.Logger
	shm           *ShmConfig      // shared memory for live config sync; read it through control(), never directly
	controlMu     sync.Mutex      // guards the lazy attach of shm
	shmParams     *ShmParams      // shared memory for param get/set (nil if not on device); use params(), don't read directly
	paramsMu      sync.Mutex      // guards the lazy attach of shmParams
	perfShm       *PerfShm        // /schwung-perf frame budget (nil until the shim creates it)
	perfMu        sync.Mutex      // guards the lazy attach of perfShm
	restartMu     sync.Mutex      // guards restartNeeded
	restartNeeded map[string]bool // modules whose native code an install replaced (#474)
	moduleIDs_    moduleIDCache   // slot / Master FX identities, refreshed slowly
	cpuSampler    *cpuSampler     // previous /proc sample, for the CPU page delta
	upgradeStatus string          // current upgrade step (empty = not upgrading)
	downloadJobs  map[string]*downloadJob
	downloadMu    sync.Mutex
	auth          *AuthGate       // Move Manager sign-in; nil only in tests that do not need it
	services      *ServiceManager // module services; nil in tests that do not need them
}

// channel returns the manager's current channel preference, safe on a
// nil pref (returns stable).
func (app *App) channel() string {
	if app == nil {
		return ChannelStable
	}
	return app.channelPref.Channel()
}

func (app *App) render(w http.ResponseWriter, r *http.Request, name string, data map[string]any) {
	t, ok := app.tmpl[name]
	if !ok {
		app.logger.Error("template not found", "template", name)
		http.Error(w, "Internal Server Error", http.StatusInternalServerError)
		return
	}
	// Inject CSRF token from cookie so forms work without JS.
	if cookie, err := r.Cookie("csrf_token"); err == nil {
		data["CSRFToken"] = cookie.Value
	}
	// Every page that names a channel or hints at a beta asks this first;
	// the feature is hidden unless manager-config.json switches it on.
	data["BetaEnabled"] = app.channelPref.Enabled()
	// While the escape hatch is on, every page says so.
	data["AuthOff"] = app.auth != nil && app.auth.Off()
	// Inject mirror enabled state for nav bar.
	if shm := app.control(); shm != nil {
		data["MirrorEnabled"] = shm.DisplayMirror()
	}
	// The toast's kind, from the same redirect that carried its text. Injected
	// HERE rather than in each handler because every page renders the flash
	// through the shared base template, and a handler that forgot it would show
	// a failure in the success colour. Only the known kinds are honoured, so a
	// hand-typed flash_type cannot inject a class name.
	switch r.URL.Query().Get("flash_type") {
	case flashSuccess:
		data["FlashType"] = flashSuccess
	case flashError:
		data["FlashType"] = flashError
	default:
		data["FlashType"] = "info"
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	// ParseFS names templates by the base filename, not the full path.
	if err := t.ExecuteTemplate(w, name, data); err != nil {
		app.logger.Error("template render", "template", name, "err", err)
		http.Error(w, "Internal Server Error", http.StatusInternalServerError)
	}
}

// renderPartial writes ONE {{define}} block with no base layout, for htmx
// fragment swaps.
//
// loadTemplates parses templates/partials/*.html into every page clone, so any
// page template can execute any partial by name; `host` names the page the
// fragment belongs to rather than selecting behaviour.
func (app *App) renderPartial(w http.ResponseWriter, r *http.Request, host, name string, data map[string]any) {
	t, ok := app.tmpl[host]
	if !ok {
		app.logger.Error("template not found", "template", host)
		http.Error(w, "Internal Server Error", http.StatusInternalServerError)
		return
	}
	if cookie, err := r.Cookie("csrf_token"); err == nil {
		data["CSRFToken"] = cookie.Value
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	if err := t.ExecuteTemplate(w, name, data); err != nil {
		app.logger.Error("partial render", "partial", name, "err", err)
		http.Error(w, "Internal Server Error", http.StatusInternalServerError)
	}
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

// -- Home --

func (app *App) handleHome(w http.ResponseWriter, r *http.Request) {
	http.Redirect(w, r, "/modules", http.StatusSeeOther)
}

// -- Modules --

func (app *App) handleModules(w http.ResponseWriter, r *http.Request) {
	cat, err := app.catalogSvc.Fetch()
	if err != nil {
		app.logger.Warn("catalog fetch failed", "err", err)
	}
	installed := discoverInstalledModules(app.basePath)

	var modules []CatalogModule
	if cat != nil {
		modules = cat.Modules
	}

	// Build catalog ID set and add built-in modules as synthetic catalog entries.
	catalogIDs := make(map[string]bool)
	for _, m := range modules {
		catalogIDs[m.ID] = true
	}

	// Hidden test/infrastructure modules.
	hiddenIDs := map[string]bool{
		"splash-test":        true,
		"standalone-example": true,
		"text-test":          true,
	}

	// Add built-in installed modules to the catalog list so they appear
	// alongside external modules. They won't have install/uninstall/update buttons.
	for id, mod := range installed {
		if catalogIDs[id] || hiddenIDs[id] {
			continue
		}
		author := mod.Author
		if author == "" {
			author = "Unknown"
		}
		modules = append(modules, CatalogModule{
			ID:            id,
			Name:          mod.Name,
			Description:   mod.Description,
			Author:        author,
			ComponentType: mod.ComponentType,
			GithubRepo:    "charlesvestal/schwung",
			MinHostVer:    "0.1.0",
		})
	}

	releaseMeta := app.catalogSvc.GetReleaseMeta()

	// Check if any installed module has an update available. Uses the
	// channel-resolved version so a beta user's "update all" button
	// doesn't stay dark when the only update is a beta.
	currentChannel := app.channel()
	hasAnyUpdate := false
	for id, inst := range installed {
		rm := releaseMeta[id]
		v := channelVersion(rm, currentChannel)
		if v == "" {
			continue
		}
		if updateAvailable(rm, v, inst.Version) {
			hasAnyUpdate = true
			break
		}
	}

	// Host version + update check (mirrors handleSystem so the modules
	// landing page can surface a Schwung host upgrade prominently).
	verBytes, _ := os.ReadFile(filepath.Join(app.basePath, "host", "version.txt"))
	hostVersion := strings.TrimSpace(string(verBytes))
	if hostVersion == "" {
		hostVersion = "unknown"
	}
	var hostLatestVersion, hostRepo, hostServedChannel, hostBetaTeaser string
	var hostUpdateAvailable, hostOfferedIsBeta bool
	if cat != nil {
		hostRepo = cat.Host.GithubRepo
		hostLatestVersion, _, hostServedChannel = hostResolveForChannel(cat.Host, currentChannel)
		hostUpdateAvailable = hostOfferIsUpdate(hostLatestVersion, hostVersion)
		hostOfferedIsBeta = hostServedChannel == ChannelBeta
		// Stable users get the same "beta X.Y.Z available" nudge that
		// modules do, when the host publishes a beta ahead of stable.
		if app.channelPref.Enabled() && currentChannel == ChannelStable && cat.Host.Channels != nil && cat.Host.Channels.Beta != nil {
			beta := cat.Host.Channels.Beta.Version
			stable := cat.Host.LatestVersion
			if cat.Host.Channels.Stable != nil && cat.Host.Channels.Stable.Version != "" {
				stable = cat.Host.Channels.Stable.Version
			}
			if beta != "" && versionNewer(beta, stable) {
				hostBetaTeaser = beta
			}
		}
	}

	// Say so when the catalog on screen came off disk because the fetch
	// failed. Every version on this page -- the host's and all 130-odd
	// modules' -- is then as old as the cache, and nothing else about the
	// render distinguishes it from a live one. That silence is what made a
	// month-old "1.0.0 available" read as a real release rather than as a
	// device that cannot reach GitHub.
	catStatus := app.catalogSvc.Status()
	catalogStale := cat != nil && !catStatus.Live
	catalogAge := ""
	if catalogStale && !catStatus.At.IsZero() {
		catalogAge = humanizeAge(time.Since(catStatus.At))
	}

	// A nil catalog (offline, or first boot before the first fetch) yields the
	// zero value, which renders no chips rather than panicking -- the module
	// list must still work with no network.
	var taxonomy CatalogTaxonomy
	if cat != nil {
		taxonomy = cat.Taxonomy
	}

	data := map[string]any{
		"Title":               "Modules",
		"Modules":             modules,
		"Taxonomy":            taxonomy,
		"Installed":           installed,
		"HasInstalled":        len(installed) > 0,
		"HasAnyUpdate":        hasAnyUpdate,
		"ReleaseMeta":         releaseMeta,
		"Channel":             currentChannel,
		"Active":              "modules",
		"HostVersion":         hostVersion,
		"HostLatestVersion":   hostLatestVersion,
		"HostRepo":            hostRepo,
		"HostUpdateAvailable": hostUpdateAvailable,
		"HostOfferedIsBeta":   hostOfferedIsBeta,
		"HostBetaTeaser":      hostBetaTeaser,
		"CatalogStale":        catalogStale,
		"CatalogAge":          catalogAge,
		"Flash":               r.URL.Query().Get("flash"),
	}
	app.render(w, r, "modules.html", data)
}

// handleModulesChannelSet updates the manager-global module channel
// preference. Redirects back to /modules on success so the change is
// reflected in the page render — the toggle is not htmx-driven because
// every update/install button on the page depends on the channel and
// re-rendering the whole list is cleaner than dozens of partial swaps.
func (app *App) handleModulesChannelSet(w http.ResponseWriter, r *http.Request) {
	value := r.FormValue("channel")
	if !app.channelPref.Enabled() {
		http.Redirect(w, r, "/modules?flash=Beta+channel+is+not+enabled", http.StatusSeeOther)
		return
	}
	if !app.channelPref.SetChannel(value) {
		http.Redirect(w, r, "/modules?flash=Unknown+channel", http.StatusSeeOther)
		return
	}
	app.logger.Info("module channel changed", "channel", app.channel())
	http.Redirect(w, r, "/modules?flash=Channel+set+to+"+app.channel(), http.StatusSeeOther)
}

// findModuleDir locates the installed directory for a module by ID.
func (app *App) findModuleDir(id string) string {
	for _, d := range moduleInstallDirs(app.basePath) {
		candidate := filepath.Join(d, id)
		if info, err := os.Stat(candidate); err == nil && info.IsDir() {
			return candidate
		}
	}
	return ""
}

func (app *App) handleModuleDetail(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	cat, _ := app.catalogSvc.Fetch()
	installed := discoverInstalledModules(app.basePath)

	var mod *CatalogModule
	if cat != nil {
		for i := range cat.Modules {
			if cat.Modules[i].ID == id {
				mod = &cat.Modules[i]
				break
			}
		}
	}
	// If not in catalog, check if it's an installed module (built-in or custom).
	builtIn := false
	if mod == nil {
		if inst, ok := installed[id]; ok {
			author := "Unknown"
			if inst.Author != "" {
				author = inst.Author
			}
			mod = &CatalogModule{
				ID:            id,
				Name:          inst.Name,
				Description:   inst.Description,
				Author:        author,
				ComponentType: inst.ComponentType,
				MinHostVer:    "0.1.0",
			}
			// Only mark as built-in if it lives at the root modules/ level (not in a category subdir).
			modDir := app.findModuleDir(id)
			if modDir != "" {
				rel, _ := filepath.Rel(filepath.Join(app.basePath, "modules"), modDir)
				builtIn = !strings.Contains(rel, string(filepath.Separator))
			}
		}
	}
	if mod == nil {
		http.NotFound(w, r)
		return
	}

	modDir := app.findModuleDir(id)

	// Build asset groups from installed module.json assets field.
	type AssetGroup struct {
		Assets         ModuleAssets
		AssetsDir      string
		FileStatuses   []AssetFileStatus
		FolderStatuses []AssetFolderStatus
	}
	var assetGroups []AssetGroup

	// Legacy single-assets compat: also populate top-level fields for templates
	// that haven't been updated to use AssetGroups yet.
	assetsDir := ""
	var moduleAssets *ModuleAssets

	if inst, ok := installed[id]; ok && len(inst.Assets) > 0 {
		for _, a := range inst.Assets {
			aDir := modDir
			if a.Path != "" && a.Path != "." {
				aDir = filepath.Join(modDir, a.Path)
			}
			var fs []AssetFileStatus
			var fds []AssetFolderStatus
			if len(a.Files) > 0 && aDir != "" {
				fs, fds = validateAssets(aDir, &a)
			}
			assetGroups = append(assetGroups, AssetGroup{
				Assets:         a,
				AssetsDir:      aDir,
				FileStatuses:   fs,
				FolderStatuses: fds,
			})
		}
		// Legacy compat: use first group
		moduleAssets = &assetGroups[0].Assets
		assetsDir = assetGroups[0].AssetsDir
	}

	// Legacy compat
	var fileStatuses []AssetFileStatus
	var folderStatuses []AssetFolderStatus
	if len(assetGroups) > 0 {
		fileStatuses = assetGroups[0].FileStatuses
		folderStatuses = assetGroups[0].FolderStatuses
	}

	// Per-module settings: if this module ships a settings-schema.json,
	// surface it inline on the detail page. Saved values + secret
	// "is_set" markers are looked up the same way as the JSON values
	// endpoint so the rendered form matches whatever the file system
	// holds right now.
	var moduleSchema *ModuleSettingsSchema
	settingValues := map[string]any{}
	secretSet := map[string]bool{}
	if schema := findModuleSchema(app.basePath, id); schema != nil {
		moduleSchema = schema
		saved := readModuleConfig(schema.ModuleDir)
		for _, section := range schema.Sections {
			for i := range section.Items {
				item := &section.Items[i]
				if item.Type == "password" {
					secretSet[item.Key] = isModuleSecretSet(schema.ModuleDir, item.Key)
					continue
				}
				if v := moduleConfigValue(schema, item, saved); v != nil {
					settingValues[item.Key] = v
				}
			}
		}
	}

	// One button per place the module is loaded; see module_webui_links.go
	// for why a bare link to web_ui.html drove the wrong module.
	webUI := app.moduleWebUILinks(id, mod.ComponentType, modDir)

	data := map[string]any{
		"Title":          mod.Name,
		"Module":         mod,
		"WebUI":          webUI,
		"Installed":      installed,
		"ModuleDir":      modDir,
		"AssetsDir":      assetsDir,
		"ModuleAssets":   moduleAssets,
		"FileStatuses":   fileStatuses,
		"FolderStatuses": folderStatuses,
		"AssetGroups":    assetGroups,
		"BuiltIn":        builtIn,
		"ReleaseMeta":    app.catalogSvc.GetReleaseMeta(),
		"Channel":        app.channel(),
		"Active":         "modules",
		"ModuleSchema":   moduleSchema,
		"SettingValues":  settingValues,
		"SecretSet":      secretSet,
		"Flash":          r.URL.Query().Get("flash"),
	}
	app.moduleServiceData(id, data)
	app.render(w, r, "module_detail.html", data)
}

// getInstallSubdir maps component_type to the install subdirectory name.
// Every value returned here MUST be in installSubdirs (payload_paths.go) —
// TestPayloadPathsCoverEveryInstallSubdir fails if one is not.
func getInstallSubdir(componentType string) string {
	switch componentType {
	case "sound_generator":
		return "sound_generators"
	case "audio_fx":
		return "audio_fx"
	case "midi_fx":
		return "midi_fx"
	case "utility":
		return "utilities"
	case "overtake":
		return "overtake"
	case "tool":
		return "tools"
	default:
		return "other"
	}
}

// ReleaseJSON is the structure of a module's release.json file.
//
// The Channels field is the beta/stable extension (see module_channel.go).
// Old release.json files (Version+DownloadURL only) still parse and are
// treated as a stable release by resolveReleaseForChannel — the channel
// feature is strictly additive.
type ReleaseJSON struct {
	Version     string                 `json:"version"`
	DownloadURL string                 `json:"download_url"`
	Channels    *ChannelSet            `json:"channels,omitempty"`
	Modules     map[string]ReleaseJSON `json:"modules,omitempty"`
}

// forModule resolves both the original single-module release.json shape and
// the multi-module shape used when one repository publishes several catalog
// entries. A multi-module document must contain the requested catalog ID; the
// caller can then fall back to the catalog asset name when it does not.
func (r ReleaseJSON) forModule(moduleID string) (ReleaseJSON, bool) {
	if len(r.Modules) == 0 {
		return r, true
	}
	moduleRelease, ok := r.Modules[moduleID]
	return moduleRelease, ok
}

// resolveDownloadURL fetches release.json for a payload and returns the URL to
// download plus the version that URL represents. Falls back to the repo's
// latest-release asset when release.json is missing or does not carry this id.
// Shared by module and platform installs: one release.json contract, one
// multi-module shape, one fallback.
func (app *App) resolveDownloadURL(repo, branch, id, assetName string) (url, version string) {
	client := &http.Client{Timeout: 120 * time.Second}
	releaseURL := fmt.Sprintf("%s/%s/%s/release.json", rawGitHubBase, repo, branch)
	app.logger.Info("fetching release.json", "url", releaseURL)

	if resp, err := client.Get(releaseURL); err == nil {
		defer resp.Body.Close()
		if resp.StatusCode == http.StatusOK {
			var rel ReleaseJSON
			if err := json.NewDecoder(resp.Body).Decode(&rel); err == nil {
				if r, ok := rel.forModule(id); ok {
					entry, served := resolveReleaseForChannel(r, app.channel())
					url, version = entry.DownloadURL, entry.Version
					app.logger.Info("release.json resolved", "id", id,
						"requested_channel", app.channel(),
						"served_channel", served, "version", version)
				} else {
					app.logger.Warn("id missing from multi-module release.json; using fallback URL", "id", id)
				}
			} else {
				app.logger.Warn("decoding release.json", "id", id, "err", err)
			}
		} else {
			app.logger.Warn("release.json not found, using fallback URL", "status", resp.StatusCode)
		}
	} else {
		app.logger.Warn("fetching release.json", "id", id, "err", err)
	}
	if url == "" {
		url = fmt.Sprintf("https://github.com/%s/releases/latest/download/%s", repo, assetName)
	}
	return url, version
}

// downloadToTemp saves a URL to a temp file under basePath (never /tmp — the
// device's root FS is ~463MB and usually full). The caller removes it.
func (app *App) downloadToTemp(url, name string) (string, error) {
	client := &http.Client{Timeout: 120 * time.Second}
	resp, err := client.Get(url)
	if err != nil {
		return "", fmt.Errorf("downloading tarball: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("download returned %d", resp.StatusCode)
	}
	tmpPath := filepath.Join(app.basePath, name)
	f, err := os.Create(tmpPath)
	if err != nil {
		return "", fmt.Errorf("creating temp file: %w", err)
	}
	if _, err := io.Copy(f, resp.Body); err != nil {
		f.Close()
		os.Remove(tmpPath)
		return "", fmt.Errorf("saving tarball: %w", err)
	}
	f.Close()
	return tmpPath, nil
}

// installModule downloads and extracts a module from its GitHub release.
func (app *App) installModule(mod *CatalogModule) error {
	return app.installModuleWithDeps(mod, map[string]bool{}, false)
}

// installModuleWithDeps installs `mod` and anything it declares in
// requires_modules, depth first.
//
// DEPENDENCIES GO FIRST. A module that needs another one needs it at the moment
// it is first loaded, not at the end of a batch -- and installing the dependent
// first means a failure part-way leaves the thing that cannot work sitting on
// the device looking installed.
//
// A dependency failure FAILS THE INSTALL, and the message names the dependency
// rather than the module the user asked for. "requires" is not a suggestion; a
// module whose effects silently do nothing because a dependency is absent is
// the outcome this exists to prevent, and it is one nobody can diagnose from
// the device.
//
// ALREADY-INSTALLED DEPENDENCIES ARE SKIPPED rather than reinstalled: a
// dependency is a floor, not a version pin, and reinstalling one would quietly
// downgrade a module the user had updated on purpose.
//
// `seen` breaks cycles. Two modules that require each other is a catalog
// mistake rather than something to support, but it must not hang the manager.
//
// asDependency is true for a module installed because another one requires
// it. Its service is not switched on: only the module the user chose gets
// that, so naming a dependency cannot add an always-on process.
func (app *App) installModuleWithDeps(mod *CatalogModule, seen map[string]bool, asDependency bool) error {
	if seen[mod.ID] {
		return nil
	}
	seen[mod.ID] = true
	existed := app.findModuleDir(mod.ID) != ""

	for _, depID := range mod.RequiresModules {
		if depID == "" || depID == mod.ID || seen[depID] {
			continue
		}
		if app.findModuleDir(depID) != "" {
			app.logger.Info("dependency already installed", "id", mod.ID, "dep", depID)
			seen[depID] = true
			continue
		}
		dep := app.findCatalogModule(depID)
		if dep == nil {
			return fmt.Errorf("%s requires %q, which is not in the catalog", mod.ID, depID)
		}
		app.logger.Info("installing dependency", "id", mod.ID, "dep", depID)
		if err := app.installModuleWithDeps(dep, seen, true); err != nil {
			return fmt.Errorf("%s requires %s, which failed to install: %w",
				mod.ID, depID, err)
		}
	}

	if err := app.checkHostCompat(mod.MinHostVer); err != nil {
		return err
	}

	downloadURL, releaseVersion := app.resolveDownloadURL(
		mod.GithubRepo, mod.DefaultBranch, mod.ID, mod.AssetName)
	app.logger.Info("downloading module", "id", mod.ID, "url", downloadURL)
	tmpPath, err := app.downloadToTemp(downloadURL, ".tmp-module-download.tar.gz")
	if err != nil {
		return err
	}
	defer os.Remove(tmpPath)

	// 3. Extract to the correct category directory.
	categoryDir := filepath.Join(app.basePath, "modules", getInstallSubdir(mod.ComponentType))
	if err := os.MkdirAll(categoryDir, 0755); err != nil {
		return fmt.Errorf("creating category dir: %w", err)
	}

	// Preserve user-owned state across upgrade. The contract is that
	// tarballs ship settings-schema.json (immutable) but never ship
	// config.json or secrets/ (mutable, user-owned). Tar's default is
	// non-destructive for untouched destination files, so these would
	// normally survive — but a misbehaving tarball that includes them
	// would clobber the user's data. Snapshot + restore protects
	// against that.
	modDir := filepath.Join(categoryDir, mod.ID)
	preserved, restoreErr := snapshotModuleUserState(modDir)
	if restoreErr != nil {
		app.logger.Warn("failed to snapshot user state pre-upgrade",
			"id", mod.ID, "err", restoreErr)
	}

	// A running service is stopped before its files change.
	svcPre := app.services.BeforeInstall(mod.ID, existed, asDependency)

	// Extract into staging, then rename each file into place -- never tar
	// straight over the live directory, which rewrites a mapped dsp.so at the
	// same inode (#474; see atomic_install.go).
	app.logger.Info("extracting module", "id", mod.ID, "dest", categoryDir)
	// The module's own min_host_version is checked on the unpacked copy,
	// before the rename, so a refused update keeps the installed version.
	replacedNative, err := extractTarballAtomicallyChecked(tmpPath, categoryDir, false,
		app.checkStagedModulesHostCompat)
	if err != nil {
		app.services.AfterInstall(mod.ID, svcPre, false)
		return err
	}
	if len(replacedNative) > 0 {
		app.markRestartNeeded(mod.ID)
		app.logger.Info("module native code replaced; running copy is unaffected until Move restarts",
			"id", mod.ID, "files", replacedNative)
	}

	if preserved != nil {
		if err := restoreModuleUserState(modDir, preserved); err != nil {
			app.logger.Warn("failed to restore user state post-upgrade",
				"id", mod.ID, "err", err)
		}
	}

	// Pin module.json's version field to the release.json version we
	// installed from. Without this, a publisher tarball whose bundled
	// module.json is one bump behind release.json traps the user in an
	// endless update loop: compare installed (old) vs release (new) →
	// "update available" → re-download same tarball → repeat.
	if err := pinInstalledModuleVersion(modDir, releaseVersion, app.logger); err != nil {
		app.logger.Warn("failed to pin module.json version", "id", mod.ID, "err", err)
	}

	// Fix ownership — schwung-manager runs as root but modules should be owned by ableton.
	chown := exec.Command("chown", "-R", "ableton:users", modDir)
	if out, err := chown.CombinedOutput(); err != nil {
		app.logger.Warn("chown failed (non-fatal)", "id", mod.ID, "err", err, "output", string(out))
	}

	// Register whatever boot target the module declares. A refusal is NOT an
	// install failure: the module works, it just gets no picker row, and the
	// reason is in the log.
	if err := app.reconcileBootTargets(); err != nil {
		app.logger.Warn("boot target registration", "id", mod.ID, "err", err)
	}

	// After chown, so a service starts on files ableton owns.
	app.services.AfterInstall(mod.ID, svcPre, true)

	app.logger.Info("module installed", "id", mod.ID, "path", categoryDir)
	return nil
}

// pinInstalledModuleVersion rewrites the installed module.json's "version"
// field to match expectedVersion (the release.json version that drove the
// install). No-ops if expectedVersion is empty, module.json is missing or
// unparseable, or the version already matches.
func pinInstalledModuleVersion(modDir, expectedVersion string, logger *slog.Logger) error {
	if expectedVersion == "" {
		return nil
	}
	modJsonPath := filepath.Join(modDir, "module.json")
	raw, err := os.ReadFile(modJsonPath)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("reading module.json: %w", err)
	}
	var parsed map[string]any
	if err := json.Unmarshal(raw, &parsed); err != nil {
		logger.Warn("module.json parse failed during version pin",
			"path", modJsonPath, "err", err)
		return nil
	}
	currentVersion, _ := parsed["version"].(string)
	if currentVersion == expectedVersion {
		return nil
	}
	logger.Info("pinning module.json version",
		"id", filepath.Base(modDir),
		"tarball_version", currentVersion,
		"release_version", expectedVersion)
	parsed["version"] = expectedVersion
	out, err := json.MarshalIndent(parsed, "", "  ")
	if err != nil {
		return fmt.Errorf("marshaling module.json: %w", err)
	}
	out = append(out, '\n')
	return os.WriteFile(modJsonPath, out, 0644)
}

// uninstallModule removes a module from disk.
func (app *App) uninstallModule(id string) error {
	modDir := app.findModuleDir(id)
	if modDir == "" {
		return fmt.Errorf("module %q not found on disk", id)
	}
	if dependents := app.installedDependentsOf(id); len(dependents) > 0 {
		return fmt.Errorf("%s is required by %s — uninstall %s first",
			id, strings.Join(dependents, ", "),
			map[bool]string{true: "it", false: "those"}[len(dependents) == 1])
	}
	app.logger.Info("uninstalling module", "id", id, "path", modDir)
	app.services.Uninstalled(id)
	if err := os.RemoveAll(modDir); err != nil {
		return err
	}
	// Takes the picker row with it, found by OWNER — boot_target.id is
	// optional and may differ from the module id.
	//
	// Warn-only, like the install path: the module IS gone by now, so
	// returning reconcile's error would report "uninstall failed" for work
	// that succeeded — and reconcile fails for reasons that have nothing to
	// do with this module (a full picker, another payload's id collision).
	if err := app.reconcileBootTargets(); err != nil {
		app.logger.Warn("boot target deregistration", "id", id, "err", err)
	}
	return nil
}

// installedDependentsOf lists the modules PRESENT ON DISK that declare `id` in
// requires_modules, sorted so the message is stable.
//
// Asks the catalog for the relationship but the DISK for who is here: a module
// the user never installed cannot pin anything, and a catalog that has moved on
// must not make an installed module un-removable by proxy.
//
// An unreachable catalog answers "nobody", so uninstall keeps working offline.
// That is the deliberate direction to fail in -- the alternative is a device
// that cannot remove a module because it cannot reach the network.
func (app *App) installedDependentsOf(id string) []string {
	// No catalog service at all is the same answer as an unreachable one:
	// nobody. uninstallModule calls this, so a nil here would turn "the
	// catalog is not configured" into a panic on a path whose whole job is
	// to keep working when the catalog cannot be consulted.
	if app == nil || app.catalogSvc == nil {
		return nil
	}
	cat, _ := app.catalogSvc.Fetch()
	if cat == nil {
		return nil
	}
	var out []string
	for i := range cat.Modules {
		m := &cat.Modules[i]
		if m.ID == id {
			continue
		}
		for _, dep := range m.RequiresModules {
			if dep == id && app.findModuleDir(m.ID) != "" {
				out = append(out, m.ID)
				break
			}
		}
	}
	sort.Strings(out)
	return out
}

// findCatalogModule looks up a module by ID in the catalog.
func (app *App) findCatalogModule(id string) *CatalogModule {
	cat, _ := app.catalogSvc.Fetch()
	if cat == nil {
		return nil
	}
	for i := range cat.Modules {
		if cat.Modules[i].ID == id {
			return &cat.Modules[i]
		}
	}
	return nil
}

// moduleRedirect sends the user back to where they came from (Referer),
// falling back to the module detail page.
// safeReturnTo accepts a caller-supplied destination only when it is a path on
// this server: a leading "/" but not "//" (which a browser reads as a
// protocol-relative URL to another host). Anything else is refused, so a
// return_to cannot be turned into an open redirect.
func safeReturnTo(v string) string {
	if len(v) < 1 || v[0] != '/' {
		return ""
	}
	if strings.HasPrefix(v, "//") || strings.Contains(v, "\\") {
		return ""
	}
	return v
}

// Flash kinds. These pick the toast's colour, so a failure cannot arrive
// looking like a success — which is what happened while every flash on every
// page was rendered as "info" regardless of what it said.
const (
	flashSuccess = "success"
	flashError   = "error"
)

func (app *App) moduleRedirect(w http.ResponseWriter, r *http.Request, id, flash, kind string) {
	// Where the form said it came from. This comes first: the Referer used
	// to be always empty (the policy was no-referrer), and relying on it is
	// how installing from the module list once dumped you on the module's
	// detail page instead of leaving you where you were.
	dest := safeReturnTo(r.FormValue("return_to"))
	if dest == "" {
		// A Referer is an absolute URL when it is sent at all, so reduce it to
		// its path before the same-origin check -- otherwise a working Referer
		// (a deployment that relaxed the policy) would be refused and land on
		// the detail page, which is the very thing being fixed.
		ref := r.Header.Get("Referer")
		if u, err := url.Parse(ref); err == nil && u.Path != "" {
			ref = u.Path
			if u.RawQuery != "" {
				ref += "?" + u.RawQuery
			}
		}
		dest = safeReturnTo(ref)
	}
	if dest == "" {
		dest = "/modules/" + id
	}
	// Re-running an install must not stack flashes on the URL forever.
	if i := strings.Index(dest, "?flash="); i >= 0 {
		dest = dest[:i]
	} else if i := strings.Index(dest, "&flash="); i >= 0 {
		dest = dest[:i]
	}
	// Append flash as query param
	sep := "?"
	if strings.Contains(dest, "?") {
		sep = "&"
	}
	dest += sep + "flash=" + flash
	if kind != "" {
		dest += "&flash_type=" + url.QueryEscape(kind)
	}
	http.Redirect(w, r, dest, http.StatusSeeOther)
}

func (app *App) handleModuleInstall(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	mod := app.findCatalogModule(id)
	if mod == nil {
		app.moduleRedirect(w, r, id, "Module+not+found:+"+id, flashError)
		return
	}
	if err := app.installModule(mod); err != nil {
		app.logger.Error("module install failed", "id", id, "err", err)
		app.moduleRedirect(w, r, id, "Install+failed:+"+err.Error(), flashError)
		return
	}
	app.moduleRedirect(w, r, id, mod.Name+"+installed+successfully"+app.restartSuffix(id)+app.serviceFlashSuffix(id), flashSuccess)
}

func (app *App) handleModuleUninstall(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	if err := app.uninstallModule(id); err != nil {
		app.logger.Error("module uninstall failed", "id", id, "err", err)
		app.moduleRedirect(w, r, id, "Uninstall+failed:+"+err.Error(), flashError)
		return
	}
	http.Redirect(w, r, uninstallRedirectDest(r), http.StatusSeeOther)
}

// Where an uninstall lands. A return_to from the list is honoured so
// uninstalling from there keeps your filter, but the fallback is the LIST and
// deliberately NOT moduleRedirect's detail page: a sideloaded module without a
// catalog entry has no detail page once removed, so landing there 404s.
func uninstallRedirectDest(r *http.Request) string {
	dest := safeReturnTo(r.FormValue("return_to"))
	if dest == "" {
		dest = "/modules"
	}
	sep := "?"
	if strings.Contains(dest, "?") {
		sep = "&"
	}
	return dest + sep + "flash=Module+uninstalled&flash_type=" + flashSuccess
}

func (app *App) handleModuleUpdate(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	mod := app.findCatalogModule(id)
	if mod == nil {
		app.moduleRedirect(w, r, id, "Module+not+found:+"+id, flashError)
		return
	}
	if err := app.installModule(mod); err != nil {
		app.logger.Error("module update failed", "id", id, "err", err)
		app.moduleRedirect(w, r, id, "Update+failed:+"+err.Error(), flashError)
		return
	}
	app.moduleRedirect(w, r, id, mod.Name+"+updated+successfully"+app.restartSuffix(id)+app.serviceFlashSuffix(id), flashSuccess)
}

func (app *App) handleModuleUpdateAll(w http.ResponseWriter, r *http.Request) {
	installed := discoverInstalledModules(app.basePath)
	var updated, failed int
	for id := range installed {
		mod := app.findCatalogModule(id)
		if mod == nil {
			continue
		}
		if err := app.installModule(mod); err != nil {
			app.logger.Error("update failed", "id", id, "err", err)
			failed++
		} else {
			updated++
		}
	}
	msg := "All+Modules+Upgraded"
	kind := flashSuccess
	if failed > 0 {
		msg = fmt.Sprintf("Updated+%d+modules,+%d+failed", updated, failed)
		kind = flashError
	}
	if n := app.takeAllRestartNeeded(); n > 0 {
		msg += fmt.Sprintf("+-+%d+replaced+native+code:+restart+Move+to+run+the+new+versions", n)
	}
	http.Redirect(w, r, "/modules?flash="+msg+"&flash_type="+kind, http.StatusSeeOther)
}

func (app *App) handleModuleInstallAll(w http.ResponseWriter, r *http.Request) {
	cat, err := app.catalogSvc.Fetch()
	if err != nil {
		app.logger.Error("install-all: fetch catalog failed", "err", err)
		http.Redirect(w, r, "/modules?flash=Install+all+failed:+"+err.Error()+"&flash_type="+flashError, http.StatusSeeOther)
		return
	}
	installed := discoverInstalledModules(app.basePath)
	var ok, failed, skipped int
	for i := range cat.Modules {
		mod := &cat.Modules[i]
		if _, alreadyInstalled := installed[mod.ID]; alreadyInstalled {
			skipped++
			continue
		}
		if err := app.installModule(mod); err != nil {
			app.logger.Error("install-all: module install failed", "id", mod.ID, "err", err)
			failed++
		} else {
			ok++
		}
	}
	// The clean wording only when nothing failed — "All Modules Installed"
	// over two failures is the same lie the uncoloured flash used to tell.
	msg := "All+Modules+Installed"
	kind := flashSuccess
	if failed > 0 {
		msg = fmt.Sprintf("Installed+%d+modules,+%d+failed", ok, failed)
		kind = flashError
	} else if skipped > 0 {
		msg = fmt.Sprintf("All+Modules+Installed+(%d+already+installed)", skipped)
	}
	http.Redirect(w, r, "/modules?flash="+msg+"&flash_type="+kind, http.StatusSeeOther)
}

// firstModuleDir returns the first directory entry among a tar's top-level
// extracted entries. Archives built on macOS can carry hidden AppleDouble
// sidecar files (e.g. "._modname") that "tar -tvf" on macOS hides but a
// non-macOS tar (as used here) extracts literally; those sort before normal
// names and are plain files, so entries[0] alone isn't reliable.
func firstModuleDir(entries []os.DirEntry) (os.DirEntry, bool) {
	for _, e := range entries {
		if e.IsDir() {
			return e, true
		}
	}
	return nil, false
}

// rawGitHubBase is where a custom install fetches release.json from. A var so
// tests can point it at an httptest server; nothing else reassigns it.
var rawGitHubBase = "https://raw.githubusercontent.com"

// customModuleChoice is one row of the multi-module chooser.
type customModuleChoice struct {
	ID      string
	Version string
}

// renderCustomModuleChooser lists the modules a multi-module release.json
// publishes; each row POSTs back to /modules/install-custom naming its id.
func (app *App) renderCustomModuleChooser(w http.ResponseWriter, r *http.Request, repo string, rel ReleaseJSON) {
	choices := make([]customModuleChoice, 0, len(rel.Modules))
	for id, m := range rel.Modules {
		entry, _ := resolveReleaseForChannel(m, app.channel())
		choices = append(choices, customModuleChoice{ID: id, Version: entry.Version})
	}
	sort.Slice(choices, func(i, j int) bool { return choices[i].ID < choices[j].ID })
	app.render(w, r, "install_custom_choose.html", map[string]any{
		"Repo":    repo,
		"Modules": choices,
	})
}

func (app *App) handleCustomInstall(w http.ResponseWriter, r *http.Request) {
	source := r.FormValue("source")
	switch source {
	case "github":
		repoInput := r.FormValue("url")
		// Normalize: strip https://github.com/ prefix if present.
		repo := strings.TrimPrefix(repoInput, "https://github.com/")
		repo = strings.TrimPrefix(repo, "http://github.com/")
		repo = strings.TrimSuffix(repo, "/")
		repo = strings.TrimSuffix(repo, ".git")

		if repo == "" || !strings.Contains(repo, "/") {
			http.Redirect(w, r, "/modules?flash=Invalid+GitHub+URL", http.StatusSeeOther)
			return
		}

		// Fetch release.json from the repo (try main, then master).
		client := &http.Client{Timeout: 30 * time.Second}
		var rel ReleaseJSON
		var found bool
		for _, branch := range []string{"main", "master"} {
			u := fmt.Sprintf("%s/%s/%s/release.json", rawGitHubBase, repo, branch)
			resp, err := client.Get(u)
			if err != nil {
				continue
			}
			defer resp.Body.Close()
			if resp.StatusCode == http.StatusOK {
				// Decode into a fresh value so a rejected main cannot leak
				// fields into master's. A multi-module file may carry only
				// `modules`: its top-level download_url is a courtesy to
				// older managers, not a requirement.
				var cand ReleaseJSON
				if json.NewDecoder(resp.Body).Decode(&cand) == nil &&
					(cand.DownloadURL != "" || len(cand.Modules) > 0) {
					rel = cand
					found = true
					break
				}
			}
		}
		if !found {
			http.Redirect(w, r, "/modules?flash=Could+not+find+release.json+in+"+repo, http.StatusSeeOther)
			return
		}

		// A repo publishing several modules: pick one, through the same
		// forModule -> channel chain catalog installs use (resolveDownloadURL).
		// A plain single-module file keeps its top-level download_url.
		downloadURL := rel.DownloadURL
		if len(rel.Modules) > 0 {
			moduleID := strings.TrimSpace(r.FormValue("module"))
			if moduleID == "" && len(rel.Modules) == 1 {
				for id := range rel.Modules {
					moduleID = id
				}
			}
			if moduleID == "" {
				app.renderCustomModuleChooser(w, r, repo, rel)
				return
			}
			sel, ok := rel.forModule(moduleID)
			if !ok {
				http.Redirect(w, r, "/modules?flash_type="+flashError+"&flash="+
					url.QueryEscape("Module "+moduleID+" is not in "+repo+"'s release.json"),
					http.StatusSeeOther)
				return
			}
			entry, served := resolveReleaseForChannel(sel, app.channel())
			app.logger.Info("custom install: release.json module resolved", "repo", repo,
				"id", moduleID, "requested_channel", app.channel(),
				"served_channel", served, "version", entry.Version)
			downloadURL = entry.DownloadURL
			if downloadURL == "" {
				http.Redirect(w, r, "/modules?flash_type="+flashError+"&flash="+
					url.QueryEscape("release.json in "+repo+" names no download_url for "+moduleID),
					http.StatusSeeOther)
				return
			}
		}

		// Download and extract.
		app.logger.Info("custom install from github", "repo", repo, "url", downloadURL)
		dlResp, err := client.Get(downloadURL)
		if err != nil || dlResp.StatusCode != http.StatusOK {
			http.Redirect(w, r, "/modules?flash=Download+failed+for+"+repo, http.StatusSeeOther)
			return
		}
		defer dlResp.Body.Close()

		// Save and extract (we don't know the component_type, extract to a temp location,
		// then read module.json to determine the correct category).
		tmpPath := filepath.Join(app.basePath, ".tmp-custom-download.tar.gz")
		tmpFile, _ := os.Create(tmpPath)
		io.Copy(tmpFile, dlResp.Body)
		tmpFile.Close()
		defer os.Remove(tmpPath)

		// Extract to a temp dir first to read module.json.
		tmpDir := filepath.Join(app.basePath, ".tmp-custom-extract")
		os.MkdirAll(tmpDir, 0755)
		defer os.RemoveAll(tmpDir)

		cmd := exec.Command("tar", "-xzf", tmpPath, "-C", tmpDir)
		if output, err := cmd.CombinedOutput(); err != nil {
			http.Redirect(w, r, "/modules?flash=Extract+failed:+"+string(output), http.StatusSeeOther)
			return
		}

		// Find module.json in the extracted directory.
		entries, _ := os.ReadDir(tmpDir)
		if len(entries) == 0 {
			http.Redirect(w, r, "/modules?flash=Tarball+is+empty", http.StatusSeeOther)
			return
		}
		modEntry, ok := firstModuleDir(entries)
		if !ok {
			http.Redirect(w, r, "/modules?flash=No+module+directory+found+in+tarball", http.StatusSeeOther)
			return
		}
		moduleDir := filepath.Join(tmpDir, modEntry.Name())
		mjData, err := os.ReadFile(filepath.Join(moduleDir, "module.json"))
		if err != nil {
			http.Redirect(w, r, "/modules?flash=No+module.json+found+in+tarball", http.StatusSeeOther)
			return
		}
		var mj struct {
			ID            string `json:"id"`
			ComponentType string `json:"component_type"`
			Capabilities  struct {
				ComponentType string `json:"component_type"`
			} `json:"capabilities"`
		}
		json.Unmarshal(mjData, &mj)

		// Custom installs have no catalog entry, so the module's own
		// min_host_version is the only guard. Checked before anything moves.
		if err := app.checkModuleJSONHostCompat(modEntry.Name(), mjData); err != nil {
			app.logger.Warn("custom install refused", "id", mj.ID, "err", err)
			http.Redirect(w, r, "/modules?flash_type="+flashError+"&flash="+
				url.QueryEscape("Install refused: "+err.Error()), http.StatusSeeOther)
			return
		}

		componentType := mj.ComponentType
		if componentType == "" {
			componentType = mj.Capabilities.ComponentType
		}

		// Move to the correct category directory.
		categoryDir := filepath.Join(app.basePath, "modules", getInstallSubdir(componentType))
		os.MkdirAll(categoryDir, 0755)
		destDir := filepath.Join(categoryDir, modEntry.Name())
		svcID := modEntry.Name() // services are keyed by folder, as findModuleDir and uninstall are
		svcPre := app.services.BeforeInstall(svcID, app.findModuleDir(modEntry.Name()) != "", false)
		// MERGE into place by rename (#474), never RemoveAll + rename: that
		// was safe for a mapped dsp.so but deleted every ROM, instrument and
		// config.json the user had in the module's folder on each reinstall.
		replacedNative, err := installTreeAtomically(moduleDir, destDir)
		if err != nil {
			app.services.AfterInstall(svcID, svcPre, false)
			http.Redirect(w, r, "/modules?flash=Install+failed:+"+err.Error(), http.StatusSeeOther)
			return
		}
		if len(replacedNative) > 0 {
			app.markRestartNeeded(mj.ID)
		}

		// Fix ownership — schwung-manager runs as root but modules should be owned by ableton.
		chown := exec.Command("chown", "-R", "ableton:users", destDir)
		if out, err := chown.CombinedOutput(); err != nil {
			app.logger.Warn("chown failed (non-fatal)", "id", mj.ID, "err", err, "output", string(out))
		}

		// Same payload shape as a catalog install, so it can declare the same
		// boot_target block. A refusal is logged, never surfaced as a failed
		// install.
		if err := app.reconcileBootTargets(); err != nil {
			app.logger.Warn("boot target registration", "id", mj.ID, "err", err)
		}

		app.services.AfterInstall(svcID, svcPre, true)

		app.logger.Info("custom module installed", "id", mj.ID, "path", destDir)
		http.Redirect(w, r, "/modules?flash=Installed+"+modEntry.Name()+"+from+GitHub"+app.restartSuffix(mj.ID)+app.serviceFlashSuffix(svcID), http.StatusSeeOther)

	case "tarball":
		file, header, err := r.FormFile("file")
		if err != nil {
			http.Redirect(w, r, "/modules?flash=No+file+provided", http.StatusSeeOther)
			return
		}
		defer file.Close()

		// Save uploaded tarball.
		tmpPath := filepath.Join(app.basePath, ".tmp-upload-"+header.Filename)
		tmpFile, err := os.Create(tmpPath)
		if err != nil {
			http.Redirect(w, r, "/modules?flash=Failed+to+save+upload", http.StatusSeeOther)
			return
		}
		io.Copy(tmpFile, file)
		tmpFile.Close()
		defer os.Remove(tmpPath)

		// Extract to temp dir to read module.json.
		tmpDir := filepath.Join(app.basePath, ".tmp-tarball-extract")
		os.MkdirAll(tmpDir, 0755)
		defer os.RemoveAll(tmpDir)

		cmd := exec.Command("tar", "-xzf", tmpPath, "-C", tmpDir)
		if output, err := cmd.CombinedOutput(); err != nil {
			http.Redirect(w, r, "/modules?flash=Extract+failed:+"+string(output), http.StatusSeeOther)
			return
		}

		entries, _ := os.ReadDir(tmpDir)
		if len(entries) == 0 {
			http.Redirect(w, r, "/modules?flash=Tarball+is+empty", http.StatusSeeOther)
			return
		}
		modEntry, ok := firstModuleDir(entries)
		if !ok {
			http.Redirect(w, r, "/modules?flash=No+module+directory+found+in+tarball", http.StatusSeeOther)
			return
		}
		moduleDir := filepath.Join(tmpDir, modEntry.Name())
		mjData, err := os.ReadFile(filepath.Join(moduleDir, "module.json"))
		if err != nil {
			http.Redirect(w, r, "/modules?flash=No+module.json+found+in+tarball", http.StatusSeeOther)
			return
		}
		var mj struct {
			ID            string `json:"id"`
			ComponentType string `json:"component_type"`
			Capabilities  struct {
				ComponentType string `json:"component_type"`
			} `json:"capabilities"`
		}
		json.Unmarshal(mjData, &mj)

		// Custom installs have no catalog entry, so the module's own
		// min_host_version is the only guard. Checked before anything moves.
		if err := app.checkModuleJSONHostCompat(modEntry.Name(), mjData); err != nil {
			app.logger.Warn("custom install refused", "id", mj.ID, "err", err)
			http.Redirect(w, r, "/modules?flash_type="+flashError+"&flash="+
				url.QueryEscape("Install refused: "+err.Error()), http.StatusSeeOther)
			return
		}

		componentType := mj.ComponentType
		if componentType == "" {
			componentType = mj.Capabilities.ComponentType
		}

		categoryDir := filepath.Join(app.basePath, "modules", getInstallSubdir(componentType))
		os.MkdirAll(categoryDir, 0755)
		destDir := filepath.Join(categoryDir, modEntry.Name())
		svcID := modEntry.Name() // services are keyed by folder, as findModuleDir and uninstall are
		svcPre := app.services.BeforeInstall(svcID, app.findModuleDir(modEntry.Name()) != "", false)
		// MERGE by rename (#474) -- see the GitHub branch above.
		replacedNative, err := installTreeAtomically(moduleDir, destDir)
		if err != nil {
			app.services.AfterInstall(svcID, svcPre, false)
			http.Redirect(w, r, "/modules?flash=Install+failed:+"+err.Error(), http.StatusSeeOther)
			return
		}
		if len(replacedNative) > 0 {
			app.markRestartNeeded(mj.ID)
		}

		// Fix ownership — schwung-manager runs as root but modules should be owned by ableton.
		chown := exec.Command("chown", "-R", "ableton:users", destDir)
		if out, err := chown.CombinedOutput(); err != nil {
			app.logger.Warn("chown failed (non-fatal)", "id", mj.ID, "err", err, "output", string(out))
		}

		// Same payload shape as a catalog install, so it can declare the same
		// boot_target block. A refusal is logged, never surfaced as a failed
		// install.
		if err := app.reconcileBootTargets(); err != nil {
			app.logger.Warn("boot target registration", "id", mj.ID, "err", err)
		}

		app.services.AfterInstall(svcID, svcPre, true)

		app.logger.Info("tarball module installed", "id", mj.ID, "path", destDir)
		http.Redirect(w, r, "/modules?flash=Installed+"+modEntry.Name()+"+from+tarball"+app.restartSuffix(mj.ID)+app.serviceFlashSuffix(svcID), http.StatusSeeOther)

	default:
		http.Redirect(w, r, "/modules?flash=Unknown+install+source", http.StatusSeeOther)
	}
}

// -- API (JSON) --

func (app *App) handleAPIModules(w http.ResponseWriter, r *http.Request) {
	cat, err := app.catalogSvc.Fetch()
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadGateway)
		return
	}
	installed := discoverInstalledModules(app.basePath)
	releaseMeta := app.catalogSvc.GetReleaseMeta()
	channel := app.channel()
	type apiModule struct {
		CatalogModule
		Installed        bool   `json:"installed"`
		InstalledVersion string `json:"installed_version,omitempty"`
		Channel          string `json:"channel"`
		OfferedVersion   string `json:"offered_version,omitempty"`
		OfferedIsBeta    bool   `json:"offered_is_beta,omitempty"`
		BetaAvailable    string `json:"beta_available,omitempty"`
	}
	var result []apiModule
	for _, m := range cat.Modules {
		am := apiModule{CatalogModule: m, Channel: channel}
		if inst, ok := installed[m.ID]; ok {
			am.Installed = true
			am.InstalledVersion = inst.Version
		}
		rm := releaseMeta[m.ID]
		am.OfferedVersion = channelVersion(rm, channel)
		if channel == ChannelBeta && rm.Channels != nil && rm.Channels.Beta != nil {
			b := rm.Channels.Beta.Version
			am.OfferedIsBeta = b != "" && versionNewer(b, channelStableVersion(rm))
		}
		if app.channelPref.Enabled() && channel == ChannelStable && rm.Channels != nil && rm.Channels.Beta != nil {
			b := rm.Channels.Beta.Version
			if b != "" && versionNewer(b, channelStableVersion(rm)) {
				am.BetaAvailable = b
			}
		}
		result = append(result, am)
	}
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(result)
}

func (app *App) handleAPIModuleInstall(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	app.logger.Info("API module install", "id", id)
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(map[string]string{"status": "started", "module": id})
}

// -- Module Assets --

func (app *App) handleModuleAssets(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	modDir := app.findModuleDir(id)
	if modDir == "" {
		http.NotFound(w, r)
		return
	}
	entries, _ := app.fileSvc.ListDir(modDir)
	data := map[string]any{
		"Title":    id + " Assets",
		"ModuleID": id,
		"Dir":      modDir,
		"Entries":  entries,
		"ModDir":   modDir,
		"Active":   "modules",
	}
	app.render(w, r, "files.html", data)
}

func (app *App) handleModuleAssetUpload(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	dest := r.FormValue("path")
	if dest == "" {
		http.Error(w, "missing path", http.StatusBadRequest)
		return
	}
	if _, err := app.fileSvc.validate(dest); err != nil {
		http.Error(w, "Forbidden: "+err.Error(), http.StatusForbidden)
		return
	}
	file, header, err := r.FormFile("file")
	if err != nil {
		http.Error(w, "missing file", http.StatusBadRequest)
		return
	}
	defer file.Close()

	target := filepath.Join(dest, header.Filename)
	out, err := os.Create(target)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer out.Close()
	io.Copy(out, file)

	app.logger.Info("asset uploaded", "module", id, "file", target)
	http.Redirect(w, r, fmt.Sprintf("/modules/%s/assets?flash=Uploaded+%s", id, header.Filename), http.StatusSeeOther)
}

func (app *App) handleModuleAssetUploadSlot(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	targetFilename := r.PathValue("filename")
	modDir := app.findModuleDir(id)
	if modDir == "" {
		http.NotFound(w, r)
		return
	}

	installed := discoverInstalledModules(app.basePath)
	inst, ok := installed[id]
	if !ok || len(inst.Assets) == 0 {
		http.Error(w, "module has no asset configuration", http.StatusBadRequest)
		return
	}

	// Find the asset group that contains this filename.
	// Also accept an assetPath query param to disambiguate.
	queryAssetPath := r.URL.Query().Get("assetPath")
	assetsDir := modDir
	found := false
	for _, a := range inst.Assets {
		if queryAssetPath != "" && a.Path != queryAssetPath {
			continue
		}
		for _, f := range a.Files {
			if f.Filename == targetFilename {
				if a.Path != "" && a.Path != "." {
					assetsDir = filepath.Join(modDir, a.Path)
				}
				found = true
				break
			}
		}
		if found {
			break
		}
		// If no specific file match, use first group with matching path
		if queryAssetPath != "" && a.Path == queryAssetPath {
			if a.Path != "" && a.Path != "." {
				assetsDir = filepath.Join(modDir, a.Path)
			}
			found = true
			break
		}
	}
	if !found {
		// Fallback: use first asset group
		if inst.Assets[0].Path != "" && inst.Assets[0].Path != "." {
			assetsDir = filepath.Join(modDir, inst.Assets[0].Path)
		}
	}

	os.MkdirAll(assetsDir, 0755)

	file, _, err := r.FormFile("file")
	if err != nil {
		http.Error(w, "missing file", http.StatusBadRequest)
		return
	}
	defer file.Close()

	target := filepath.Join(assetsDir, targetFilename)
	if !strings.HasPrefix(filepath.Clean(target), filepath.Clean(assetsDir)) {
		http.Error(w, "invalid filename", http.StatusForbidden)
		return
	}

	out, err := os.Create(target)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer out.Close()
	io.Copy(out, file)

	app.logger.Info("asset slot upload", "module", id, "file", target)
	http.Redirect(w, r, fmt.Sprintf("/modules/%s?flash=Uploaded+%s", id, targetFilename), http.StatusSeeOther)
}

func (app *App) handleModuleAssetDelete(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	targetFilename := r.PathValue("filename")
	modDir := app.findModuleDir(id)
	if modDir == "" {
		http.NotFound(w, r)
		return
	}

	installed := discoverInstalledModules(app.basePath)
	inst, ok := installed[id]
	if !ok || len(inst.Assets) == 0 {
		http.Error(w, "module has no asset configuration", http.StatusBadRequest)
		return
	}

	// Find which asset group contains this file.
	queryAssetPath := r.URL.Query().Get("assetPath")
	assetsDir := modDir
	for _, a := range inst.Assets {
		if queryAssetPath != "" && a.Path != queryAssetPath {
			continue
		}
		for _, f := range a.Files {
			if f.Filename == targetFilename {
				if a.Path != "" && a.Path != "." {
					assetsDir = filepath.Join(modDir, a.Path)
				}
				break
			}
		}
	}
	// Fallback: use first asset group
	if assetsDir == modDir && inst.Assets[0].Path != "" && inst.Assets[0].Path != "." {
		assetsDir = filepath.Join(modDir, inst.Assets[0].Path)
	}

	target := filepath.Join(assetsDir, targetFilename)
	if !strings.HasPrefix(filepath.Clean(target), filepath.Clean(assetsDir)) {
		http.Error(w, "invalid filename", http.StatusForbidden)
		return
	}

	if err := os.Remove(target); err != nil {
		app.logger.Error("asset delete failed", "module", id, "file", target, "err", err)
	} else {
		app.logger.Info("asset deleted", "module", id, "file", target)
	}

	http.Redirect(w, r, fmt.Sprintf("/modules/%s?flash=Deleted+%s", id, targetFilename), http.StatusSeeOther)
}

// -- Files --

func (app *App) handleFiles(w http.ResponseWriter, r *http.Request) {
	dir := r.URL.Query().Get("path")
	if dir == "" {
		dir = app.fileSvc.AllowedRoots[0]
	}
	entries, err := app.fileSvc.ListDir(dir)
	if err != nil {
		app.logger.Error("list dir", "path", dir, "err", err)
		http.Error(w, "Could not list directory: "+err.Error(), http.StatusForbidden)
		return
	}

	// Build breadcrumbs.
	type crumb struct {
		Name string
		Path string
	}
	var crumbs []crumb
	parts := strings.Split(strings.Trim(dir, "/"), "/")
	for i := range parts {
		p := "/" + strings.Join(parts[:i+1], "/")
		crumbs = append(crumbs, crumb{Name: parts[i], Path: p})
	}

	// Compute parent directory (empty if at an allowed root).
	parentDir := ""
	cleanDir := filepath.Clean(dir)
	for _, root := range app.fileSvc.AllowedRoots {
		if cleanDir != filepath.Clean(root) && strings.HasPrefix(cleanDir, filepath.Clean(root)) {
			parentDir = filepath.Dir(cleanDir)
			break
		}
	}

	data := map[string]any{
		"Title":       "Files",
		"Dir":         dir,
		"ParentDir":   parentDir,
		"Entries":     entries,
		"Breadcrumbs": crumbs,
		"Flash":       r.URL.Query().Get("flash"),
		"Active":      "files",
	}
	app.render(w, r, "files.html", data)
}

func (app *App) handleFileUpload(w http.ResponseWriter, r *http.Request) {
	// Ensure multipart is parsed for drag-drop uploads.
	if r.MultipartForm == nil {
		r.ParseMultipartForm(multipartMemory)
	}
	dest := r.FormValue("path")
	if dest == "" {
		app.logger.Error("upload: missing path", "content-type", r.Header.Get("Content-Type"), "form", r.Form)
		http.Error(w, "missing destination", http.StatusBadRequest)
		return
	}
	file, header, err := r.FormFile("file")
	if err != nil {
		app.logger.Error("upload: missing file", "err", err, "path", dest)
		http.Error(w, "missing file field", http.StatusBadRequest)
		return
	}
	defer file.Close()

	if _, err := app.fileSvc.validate(dest); err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}

	target := filepath.Join(dest, header.Filename)
	out, err := os.Create(target)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	n, copyErr := io.Copy(out, file)
	closeErr := out.Close()

	app.logger.Info("file uploaded",
		"target", target,
		"content_length", r.ContentLength,
		"part_size", header.Size,
		"bytes_written", n,
		"copy_err", copyErr,
		"close_err", closeErr,
		"user_agent", r.Header.Get("User-Agent"))
	// For AJAX/fetch requests, return 200 instead of redirect.
	if r.Header.Get("X-CSRF-Token") != "" {
		w.WriteHeader(http.StatusOK)
		fmt.Fprintf(w, "Uploaded %s", header.Filename)
		return
	}
	http.Redirect(w, r, "/files?path="+dest+"&flash=Uploaded+"+header.Filename, http.StatusSeeOther)
}

func (app *App) handleFileDownload(w http.ResponseWriter, r *http.Request) {
	path := r.URL.Query().Get("path")
	clean, err := app.fileSvc.validate(path)
	if err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}
	info, err := os.Stat(clean)
	if err != nil || info.IsDir() {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Disposition", "attachment; filename=\""+filepath.Base(clean)+"\"")
	http.ServeFile(w, r, clean)
}

func (app *App) handleFileMkdir(w http.ResponseWriter, r *http.Request) {
	parent := r.FormValue("path")
	name := r.FormValue("name")
	if parent == "" || name == "" {
		http.Error(w, "missing path or name", http.StatusBadRequest)
		return
	}
	target := filepath.Join(parent, name)
	if _, err := app.fileSvc.validate(target); err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}
	if err := os.MkdirAll(target, 0755); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	app.logger.Info("mkdir", "path", target)
	if r.Header.Get("X-CSRF-Token") != "" {
		w.WriteHeader(http.StatusOK)
		return
	}
	http.Redirect(w, r, "/files?path="+parent+"&flash=Created+"+name, http.StatusSeeOther)
}

func (app *App) handleFileRename(w http.ResponseWriter, r *http.Request) {
	oldPath := r.FormValue("path")
	newName := r.FormValue("name")
	if oldPath == "" || newName == "" {
		http.Error(w, "missing path or name", http.StatusBadRequest)
		return
	}
	clean, err := app.fileSvc.validate(oldPath)
	if err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}
	newPath := filepath.Join(filepath.Dir(clean), newName)
	if _, err := app.fileSvc.validate(newPath); err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}
	if err := os.Rename(clean, newPath); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	app.logger.Info("rename", "from", clean, "to", newPath)
	dir := filepath.Dir(clean)
	http.Redirect(w, r, "/files?path="+dir+"&flash=Renamed", http.StatusSeeOther)
}

func (app *App) handleFileDelete(w http.ResponseWriter, r *http.Request) {
	path := r.FormValue("path")
	clean, err := app.fileSvc.validate(path)
	if err != nil {
		http.Error(w, "Forbidden", http.StatusForbidden)
		return
	}
	if err := os.RemoveAll(clean); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	app.logger.Info("delete", "path", clean)
	if r.Header.Get("X-CSRF-Token") != "" {
		w.WriteHeader(http.StatusOK)
		return
	}
	dir := filepath.Dir(clean)
	http.Redirect(w, r, "/files?path="+dir+"&flash=Deleted", http.StatusSeeOther)
}

// -- Config --

// readJSONFile reads a JSON file into a map, returning an empty map if missing or invalid.
func readJSONFile(path string) map[string]any {
	data, err := os.ReadFile(path)
	if err != nil {
		return map[string]any{}
	}
	var m map[string]any
	if err := json.Unmarshal(data, &m); err != nil {
		return map[string]any{}
	}
	return m
}

// writeJSONFile writes a map as pretty-printed JSON to path, creating parent dirs.
func writeJSONFile(path string, m map[string]any) error {
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return err
	}
	pretty, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(path, append(pretty, '\n'), 0644)
}

// jsonBool extracts a bool from a map key, with a default.
func jsonBool(m map[string]any, key string, def bool) bool {
	v, ok := m[key]
	if !ok {
		return def
	}
	switch b := v.(type) {
	case bool:
		return b
	default:
		return def
	}
}

// jsonFloat extracts a float64 from a map key, with a default.
func jsonFloat(m map[string]any, key string, def float64) float64 {
	v, ok := m[key]
	if !ok {
		return def
	}
	switch f := v.(type) {
	case float64:
		return f
	default:
		return def
	}
}

// loadSettingsSchema reads and parses the settings-schema.json file.
func (app *App) loadSettingsSchema() ([]SettingsSection, error) {
	schemaPath := filepath.Join(app.basePath, "shared", "settings-schema.json")
	data, err := os.ReadFile(schemaPath)
	if err != nil {
		return nil, fmt.Errorf("reading settings schema: %w", err)
	}
	var sections []SettingsSection
	if err := json.Unmarshal(data, &sections); err != nil {
		return nil, fmt.Errorf("parsing settings schema: %w", err)
	}
	return sections, nil
}

// settingsKeyMapping maps schema keys to their config file keys.
// Keys not listed here are assumed to match 1:1 with shadow_config.json.
var settingsToShadowConfig = map[string]string{
	"overlay_knobs":          "overlay_knobs_mode",
	"screen_reader_debounce": "tts_debounce_ms",
	"resample_bridge":        "resample_bridge_mode",
	"link_audio_publish":     "link_audio_publish",
	"pad_typing":             "pad_typing",
	"text_preview":           "text_preview",
	"browser_preview":        "browser_preview",
	"auto_update_check":      "auto_update_check",
	"screen_reader_enabled":  "screen_reader_enabled",
	"screen_reader_engine":   "screen_reader_engine",
	"screen_reader_speed":    "screen_reader_speed",
	"screen_reader_pitch":    "screen_reader_pitch",
	"screen_reader_volume":   "screen_reader_volume",
}

// settingsToFeatures maps schema keys to features.json keys.
var settingsToFeatures = map[string]string{
	"display_mirror":         "display_mirror_enabled",
	"set_pages_enabled":      "set_pages_enabled",
	"link_audio_routing":     "link_audio_enabled",
	"skipback_shortcut":      "skipback_require_volume",
	"skipback_seconds":       "skipback_seconds",
	"midi_indicator_enabled": "midi_indicator_enabled",
	"stay_in_shadow":         "stay_in_shadow",
}

// Two settings the device keeps in files of their OWN, so neither map above
// can describe them. Both were written into shadow_config.json for as long as
// the page offered them, where nothing on the device reads them: the page
// showed the new value (it reads back its own write) and the Move ignored it.
//
//	param_view         -> param_view.json {"param_view": 0|1}; shadow_ui.js
//	                      re-reads it on its 2 s config sync
//	shadow_ui_trigger  -> features.json "shadow_ui_trigger" as a NAME, which is
//	                      what load_feature_config parses; applied live via SHM
var shadowUITriggerNames = []string{"long_press", "shift_vol", "both"}

func (app *App) paramViewPath() string {
	return filepath.Join(app.basePath, "param_view.json")
}

// readParamView returns the device's Param View (0 List, 1 Knobs), default
// Knobs as in shadow_ui.js.
func (app *App) readParamView() float64 {
	if v, ok := readJSONFile(app.paramViewPath())["param_view"].(float64); ok {
		return v
	}
	return 1
}

// readShadowUITrigger maps features.json's name back to the schema index,
// default Both as in the shim.
func readShadowUITrigger(ft map[string]any) float64 {
	if name, ok := ft["shadow_ui_trigger"].(string); ok {
		for i, n := range shadowUITriggerNames {
			if n == name {
				return float64(i)
			}
		}
	}
	return 2
}

// deviceOwnedSettingValues overlays the two file-owned settings onto a values
// map, after the shadow_config.json pass — which may still hold a stale copy
// of either from before this was fixed.
func (app *App) deviceOwnedSettingValues(values map[string]any, ft map[string]any) {
	values["param_view"] = app.readParamView()
	values["shadow_ui_trigger"] = readShadowUITrigger(ft)
}

func (app *App) handleConfig(w http.ResponseWriter, r *http.Request) {
	sections, err := app.loadSettingsSchema()
	if err != nil {
		app.logger.Error("failed to load settings schema", "err", err)
		http.Error(w, "Failed to load settings schema", http.StatusInternalServerError)
		return
	}

	shadowPath := filepath.Join(app.basePath, "shadow_config.json")
	featuresPath := filepath.Join(app.basePath, "config", "features.json")

	sc := readJSONFile(shadowPath)
	ft := readJSONFile(featuresPath)

	// Build merged values map using schema keys.
	values := make(map[string]any)

	// Map features.json into schema keys.
	for schemaKey, featKey := range settingsToFeatures {
		if schemaKey == "skipback_shortcut" {
			// skipback_require_volume (bool) -> skipback_shortcut (0 or 1)
			if jsonBool(ft, featKey, false) {
				values[schemaKey] = float64(1)
			} else {
				values[schemaKey] = float64(0)
			}
		} else if schemaKey == "skipback_seconds" {
			// skipback_seconds (number) — fall back to 30 if missing/invalid
			if v, ok := ft[featKey]; ok {
				if n, ok2 := v.(float64); ok2 {
					values[schemaKey] = n
				} else {
					values[schemaKey] = float64(30)
				}
			} else {
				values[schemaKey] = float64(30)
			}
		} else if schemaKey == "link_audio_routing" {
			// link_audio_enabled -> link_audio_routing (bool)
			values[schemaKey] = jsonBool(ft, featKey, false)
		} else {
			values[schemaKey] = jsonBool(ft, featKey, false)
		}
	}

	// Map shadow_config.json into schema keys.
	for schemaKey, scKey := range settingsToShadowConfig {
		if v, ok := sc[scKey]; ok {
			values[schemaKey] = v
		}
	}
	app.deviceOwnedSettingValues(values, ft)

	data := map[string]any{
		"Title":    "Settings",
		"Flash":    r.URL.Query().Get("flash"),
		"Active":   "config",
		"Sections": sections,
		"Values":   values,
	}
	app.render(w, r, "config.html", data)
}

func (app *App) handleConfigValues(w http.ResponseWriter, r *http.Request) {
	sections, _ := app.loadSettingsSchema()
	shadowConfig := readJSONFile(filepath.Join(app.basePath, "shadow_config.json"))
	features := readJSONFile(filepath.Join(app.basePath, "config", "features.json"))

	values := make(map[string]any)
	for _, section := range sections {
		for _, item := range section.Items {
			configKey := item.Key
			if mapped, ok := settingsToShadowConfig[item.Key]; ok {
				configKey = mapped
			}
			if v, ok := shadowConfig[configKey]; ok {
				values[item.Key] = v
			}
			if featKey, ok := settingsToFeatures[item.Key]; ok {
				if v, ok := features[featKey]; ok {
					values[item.Key] = v
				}
			}
		}
	}

	app.deviceOwnedSettingValues(values, features)

	// Overlay with live values from shared memory (source of truth for device state).
	if shm := app.control(); shm != nil {
		values["display_mirror"] = shm.DisplayMirror()
		values["overlay_knobs"] = float64(shm.OverlayKnobsMode())
		values["screen_reader_enabled"] = shm.TTSEnabled()
		if shm.TTSEngine() == 1 {
			values["screen_reader_engine"] = "flite"
		} else {
			values["screen_reader_engine"] = "espeak"
		}
		values["screen_reader_speed"] = float64(shm.TTSSpeed())
		values["screen_reader_pitch"] = float64(shm.TTSPitch())
		values["screen_reader_volume"] = float64(shm.TTSVolume())
		values["screen_reader_debounce"] = float64(shm.TTSDebounce())
		values["set_pages_enabled"] = shm.SetPagesEnabled()
		values["stay_in_shadow"] = shm.StayInShadow()
		values["midi_indicator_enabled"] = shm.MidiIndicator()
		if t := shm.ShadowUITrigger(); t <= 2 {
			values["shadow_ui_trigger"] = float64(t)
		}
		values["skipback_shortcut"] = float64(boolToInt(shm.SkipbackRequireVolume()))
		if s := shm.SkipbackSeconds(); s > 0 {
			values["skipback_seconds"] = float64(s)
		}
	}

	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(values)
}

func boolToInt(v bool) int {
	if v {
		return 1
	}
	return 0
}

func (app *App) handleConfigSetSetting(w http.ResponseWriter, r *http.Request) {
	key := r.FormValue("key")
	value := r.FormValue("value")
	if key == "" {
		http.Error(w, `{"ok":false,"error":"missing key"}`, http.StatusBadRequest)
		return
	}

	sections, err := app.loadSettingsSchema()
	if err != nil {
		app.logger.Error("failed to load settings schema for set", "err", err)
		http.Error(w, `{"ok":false,"error":"schema load error"}`, http.StatusInternalServerError)
		return
	}

	// Find the schema item for this key so we know the type.
	var item *SettingsItem
	for _, section := range sections {
		for i := range section.Items {
			if section.Items[i].Key == key {
				item = &section.Items[i]
				break
			}
		}
		if item != nil {
			break
		}
	}
	if item == nil {
		http.Error(w, `{"ok":false,"error":"unknown setting key"}`, http.StatusBadRequest)
		return
	}

	shadowPath := filepath.Join(app.basePath, "shadow_config.json")
	featuresPath := filepath.Join(app.basePath, "config", "features.json")

	if key == "param_view" {
		n, err := strconv.Atoi(value)
		if err != nil || n < 0 || n > 1 {
			http.Error(w, `{"ok":false,"error":"bad value"}`, http.StatusBadRequest)
			return
		}
		pv := readJSONFile(app.paramViewPath())
		pv["param_view"] = n
		if err := writeJSONFile(app.paramViewPath(), pv); err != nil {
			http.Error(w, `{"ok":false,"error":"write failed"}`, http.StatusInternalServerError)
			return
		}
	} else if key == "shadow_ui_trigger" {
		n, err := strconv.Atoi(value)
		if err != nil || n < 0 || n >= len(shadowUITriggerNames) {
			http.Error(w, `{"ok":false,"error":"bad value"}`, http.StatusBadRequest)
			return
		}
		ft := readJSONFile(featuresPath)
		ft["shadow_ui_trigger"] = shadowUITriggerNames[n]
		if err := writeJSONFile(featuresPath, ft); err != nil {
			http.Error(w, `{"ok":false,"error":"write failed"}`, http.StatusInternalServerError)
			return
		}
	} else if featKey, isFeat := settingsToFeatures[key]; isFeat {
		// Feature flag — read, update, write features.json.
		ft := readJSONFile(featuresPath)
		switch key {
		case "skipback_shortcut":
			val, _ := strconv.Atoi(value)
			ft[featKey] = val != 0
		case "skipback_seconds":
			val, err := strconv.Atoi(value)
			if err != nil || val < 30 {
				val = 30
			}
			if val > 300 {
				val = 300
			}
			ft[featKey] = val
		default:
			ft[featKey] = value == "true"
		}
		if err := writeJSONFile(featuresPath, ft); err != nil {
			http.Error(w, `{"ok":false,"error":"write failed"}`, http.StatusInternalServerError)
			return
		}
		// Also write to shadow_config.json for live sync with shadow UI.
		sc := readJSONFile(shadowPath)
		switch item.Type {
		case "enum":
			if n, err := strconv.ParseFloat(value, 64); err == nil {
				sc[key] = n
			} else {
				sc[key] = value
			}
		case "int":
			n, _ := strconv.Atoi(value)
			sc[key] = n
		default:
			sc[key] = value == "true"
		}
		writeJSONFile(shadowPath, sc)
	} else {
		// Shadow config — read, update, write shadow_config.json.
		sc := readJSONFile(shadowPath)
		scKey := key
		if mapped, ok := settingsToShadowConfig[key]; ok {
			scKey = mapped
		}
		switch item.Type {
		case "bool":
			sc[scKey] = value == "true"
		case "enum":
			if n, err := strconv.ParseFloat(value, 64); err == nil {
				sc[scKey] = n
			} else {
				sc[scKey] = value
			}
		case "int":
			n, _ := strconv.Atoi(value)
			sc[scKey] = n
		case "float":
			f, _ := strconv.ParseFloat(value, 64)
			sc[scKey] = f
		}
		if err := writeJSONFile(shadowPath, sc); err != nil {
			http.Error(w, `{"ok":false,"error":"write failed"}`, http.StatusInternalServerError)
			return
		}

	}

	app.logger.Info("config setting updated", "key", key, "value", value)

	// Apply to shared memory for instant effect (no JS tick() involvement).
	app.applyShmSetting(key, value)

	// JSON response for AJAX callers.
	if r.Header.Get("X-CSRF-Token") != "" {
		w.Header().Set("Content-Type", "application/json")
		w.Write([]byte(`{"ok":true}`))
		return
	}
	// Fallback redirect for non-AJAX.
	http.Redirect(w, r, "/config", http.StatusSeeOther)
}

// applyShmSetting writes a config setting directly to shared memory for
// instant effect. This bypasses the JS tick() path entirely, avoiding the
// SIGABRT that occurred when syncSettingsFromConfigFile() was called from tick().
func (app *App) applyShmSetting(key, value string) {
	shm := app.control()
	if shm == nil {
		return
	}
	switch key {
	case "display_mirror":
		shm.SetDisplayMirror(value == "true")
	case "overlay_knobs":
		if v, err := strconv.Atoi(value); err == nil {
			shm.SetOverlayKnobsMode(uint8(v))
		}
	case "screen_reader_enabled":
		shm.SetTTSEnabled(value == "true")
	case "screen_reader_engine":
		if value == "flite" {
			shm.SetTTSEngine(1)
		} else {
			shm.SetTTSEngine(0)
		}
	case "screen_reader_speed":
		if v, err := strconv.ParseFloat(value, 32); err == nil {
			shm.SetTTSSpeed(float32(v))
		}
	case "screen_reader_pitch":
		if v, err := strconv.Atoi(value); err == nil {
			shm.SetTTSPitch(uint16(v))
		}
	case "screen_reader_volume":
		if v, err := strconv.Atoi(value); err == nil {
			shm.SetTTSVolume(uint8(v))
		}
	case "screen_reader_debounce":
		if v, err := strconv.Atoi(value); err == nil {
			shm.SetTTSDebounce(uint16(v))
		}
	case "set_pages_enabled":
		shm.SetSetPagesEnabled(value == "true")
	case "stay_in_shadow":
		shm.SetStayInShadow(value == "true")
	case "midi_indicator_enabled":
		shm.SetMidiIndicator(value == "true")
	case "shadow_ui_trigger":
		if v, err := strconv.Atoi(value); err == nil && v >= 0 && v < len(shadowUITriggerNames) {
			shm.SetShadowUITrigger(uint8(v))
		}
	case "skipback_shortcut":
		shm.SetSkipbackRequireVolume(value != "0" && value != "false")
	case "skipback_seconds":
		if v, err := strconv.Atoi(value); err == nil {
			if v < 30 {
				v = 30
			}
			if v > 300 {
				v = 300
			}
			shm.SetSkipbackSeconds(uint16(v))
		}
	}
}

// -- System --

func (app *App) handleSystem(w http.ResponseWriter, r *http.Request) {
	// Read version.
	verBytes, err := os.ReadFile(filepath.Join(app.basePath, "host", "version.txt"))
	version := "unknown"
	if err == nil {
		version = strings.TrimSpace(string(verBytes))
	}

	// Best-effort catalog fetch for update check. Route through the
	// channel resolver so beta users see the newest beta build (and
	// their Upgrade button installs it).
	var latestVersion, hostRepo, hostBetaTeaser string
	var updateAvailable, offeredIsBeta bool
	currentChannel := app.channel()
	cat, err := app.catalogSvc.Fetch()
	if err == nil && cat != nil {
		hostRepo = cat.Host.GithubRepo
		var served string
		latestVersion, _, served = hostResolveForChannel(cat.Host, currentChannel)
		updateAvailable = hostOfferIsUpdate(latestVersion, version)
		offeredIsBeta = served == ChannelBeta
		if app.channelPref.Enabled() && currentChannel == ChannelStable && cat.Host.Channels != nil && cat.Host.Channels.Beta != nil {
			beta := cat.Host.Channels.Beta.Version
			stable := cat.Host.LatestVersion
			if cat.Host.Channels.Stable != nil && cat.Host.Channels.Stable.Version != "" {
				stable = cat.Host.Channels.Stable.Version
			}
			if beta != "" && versionNewer(beta, stable) {
				hostBetaTeaser = beta
			}
		}
	}

	// Disk usage via stat (simplified).
	var diskTotal, diskFree uint64
	var stat syscall.Statfs_t
	if err := syscall.Statfs(app.basePath, &stat); err == nil {
		diskTotal = stat.Blocks * uint64(stat.Bsize)
		diskFree = stat.Bavail * uint64(stat.Bsize)
	}

	data := map[string]any{
		"Title":           "System",
		"Version":         version,
		"LatestVersion":   latestVersion,
		"HostRepo":        hostRepo,
		"UpdateAvailable": updateAvailable,
		"OfferedIsBeta":   offeredIsBeta,
		"BetaTeaser":      hostBetaTeaser,
		"Channel":         currentChannel,
		"DiskTotal":       int64(diskTotal),
		"DiskFree":        int64(diskFree),
		"DiskUsed":        int64(diskTotal - diskFree),
		"DiskPercent":     0,
		"Flash":           r.URL.Query().Get("flash"),
		"Active":          "system",
		"Services":        app.services.List(),
	}
	if diskTotal > 0 {
		data["DiskPercent"] = int((diskTotal - diskFree) * 100 / diskTotal)
	}
	app.render(w, r, "system.html", data)
}

// handleBoot shows the boot registry as the picker on the device shows it:
// Schwung first, then every registered target sorted by id, and Stock LAST —
// the order bs_build_rows (src/host/boot_select_core.c) produces, mirrored by
// bootPageRows. A page that lists them in another order means "the third row"
// picks two different targets on the page and at boot. The registered count is shown against bootPickerTargetCap because
// bs_row_insert_sorted drops the overflow SILENTLY in id order — a dropped
// row is otherwise unattributable from the device.
func (app *App) handleBoot(w http.ResponseWriter, r *http.Request) {
	reg := bootTargetsDir()
	entries, err := listRegistryEntries(reg)
	if err != nil {
		app.logger.Error("listing boot targets", "err", err)
	}
	current, _ := readBootDefault(reg)
	rows := bootPageRows(entries, current)

	var registered int
	for _, e := range entries {
		if e.ID != "schwung" {
			registered++
		}
	}
	data := map[string]any{
		"Title":      "Boot",
		"Active":     "boot",
		"Rows":       rows,
		"Registered": registered,
		"Cap":        bootPickerTargetCap,
		"OverCap":    registered > bootPickerTargetCap,
		"Flash":      r.URL.Query().Get("flash"),
	}
	app.render(w, r, "boot.html", data)
}

// handleBootSetDefault writes the chosen boot default. setBootDefault refuses
// an id that is neither "stock" nor registered, so a typo'd or removed id
// cannot be written here.
func (app *App) handleBootSetDefault(w http.ResponseWriter, r *http.Request) {
	id := r.FormValue("id")
	if err := app.setBootDefault(id); err != nil {
		http.Redirect(w, r, "/boot?flash="+url.QueryEscape("Could not set default: "+err.Error())+"&flash_type="+flashError,
			http.StatusSeeOther)
		return
	}
	http.Redirect(w, r, "/boot?flash="+url.QueryEscape("Boot default is now "+id)+"&flash_type="+flashSuccess,
		http.StatusSeeOther)
}

// handleSystemRepair shows the dedicated repair page with the SSH
// bootstrap command + GUI installer fallback. Reachable from the
// banner on every page (see partials/repair_banner.html).
func (app *App) handleSystemRepair(w http.ResponseWriter, r *http.Request) {
	host := r.Host
	// Strip port if present so the SSH command says move.local rather
	// than move.local:7700. The banner asks for a hostname/IP for ssh.
	if i := strings.IndexByte(host, ':'); i >= 0 {
		host = host[:i]
	}
	if host == "" {
		host = "move.local"
	}
	data := map[string]any{
		"Title":       "Repair",
		"Active":      "system",
		"Hostname":    host,
		"NeedsRepair": repairNeeded(),
	}
	app.render(w, r, "repair.html", data)
}

// handleSystemRepairRecheck invalidates the bootstrap-needed cache and
// redirects back to /system/repair so the user can verify their fix
// took without waiting 30s for the cache to expire.
func (app *App) handleSystemRepairRecheck(w http.ResponseWriter, r *http.Request) {
	invalidateRepairCache()
	http.Redirect(w, r, "/system/repair", http.StatusSeeOther)
}

func (app *App) handleSystemCheckUpdate(w http.ResponseWriter, r *http.Request) {
	// Refresh, not Fetch: the user pressed a button that says it checks.
	cat, err := app.catalogSvc.Refresh()
	if err != nil {
		http.Redirect(w, r, "/system?flash=Failed+to+check:+"+err.Error(), http.StatusSeeOther)
		return
	}
	version, _, served := hostResolveForChannel(cat.Host, app.channel())
	msg := "Latest+version:+" + version
	if served == ChannelBeta {
		msg += "+(beta)"
	}
	http.Redirect(w, r, "/system?flash="+msg, http.StatusSeeOther)
}

func (app *App) setUpgradeStatus(status string) {
	app.upgradeStatus = status
	// Write to file for shadow UI to display on OLED.
	statusPath := filepath.Join(app.basePath, "upgrade_status")
	if status == "" {
		os.Remove(statusPath)
	} else {
		os.WriteFile(statusPath, []byte(status), 0644)
	}
	app.logger.Info("upgrade status", "step", status)
}

func (app *App) handleUpgradeStatus(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(map[string]string{"status": app.upgradeStatus})
}

func (app *App) handleSystemUpgrade(w http.ResponseWriter, r *http.Request) {
	app.logger.Info("system upgrade requested")

	// 1. Fetch catalog.
	cat, err := app.catalogSvc.Fetch()
	if err != nil {
		http.Redirect(w, r, "/system?flash=Failed+to+fetch+catalog:+"+err.Error(), http.StatusSeeOther)
		return
	}

	// 2. Compare versions. Route through the channel resolver so a
	// beta user's Upgrade button installs the beta build, not the
	// stable one, and quietly falls back onto stable once stable
	// catches up.
	verBytes, _ := os.ReadFile(filepath.Join(app.basePath, "host", "version.txt"))
	installedVersion := strings.TrimSpace(string(verBytes))
	latestVersion, downloadURL, servedChannel := hostResolveForChannel(cat.Host, app.channel())
	app.logger.Info("host upgrade resolved",
		"requested_channel", app.channel(),
		"served_channel", servedChannel,
		"version", latestVersion)

	if latestVersion != "" && latestVersion == installedVersion {
		http.Redirect(w, r, "/system?flash=Already+up+to+date+("+installedVersion+")", http.StatusSeeOther)
		return
	}

	if err := app.checkHostCompat(cat.Host.MinHostVersion); err != nil {
		app.logger.Warn("host upgrade blocked", "min", cat.Host.MinHostVersion, "installed", installedVersion, "err", err)
		http.Redirect(w, r, "/system?flash=Upgrade+blocked:+"+err.Error(), http.StatusSeeOther)
		return
	}

	if downloadURL == "" {
		http.Redirect(w, r, "/system?flash=No+download+URL+in+catalog", http.StatusSeeOther)
		return
	}

	// 3. Download the tarball.
	tarPath := filepath.Join(app.basePath, "schwung-upgrade.tar.gz")
	app.logger.Info("downloading upgrade", "url", downloadURL, "dest", tarPath)

	client := &http.Client{Timeout: 300 * time.Second}
	dlResp, err := client.Get(downloadURL)
	if err != nil {
		http.Redirect(w, r, "/system?flash=Download+failed:+"+err.Error(), http.StatusSeeOther)
		return
	}
	defer dlResp.Body.Close()
	if dlResp.StatusCode != http.StatusOK {
		http.Redirect(w, r, "/system?flash=Download+returned+"+strconv.Itoa(dlResp.StatusCode), http.StatusSeeOther)
		return
	}

	tarFile, err := os.Create(tarPath)
	if err != nil {
		http.Redirect(w, r, "/system?flash=Failed+to+create+file:+"+err.Error(), http.StatusSeeOther)
		return
	}
	if _, err := io.Copy(tarFile, dlResp.Body); err != nil {
		tarFile.Close()
		os.Remove(tarPath)
		http.Redirect(w, r, "/system?flash=Download+write+failed:+"+err.Error(), http.StatusSeeOther)
		return
	}
	tarFile.Close()

	app.logger.Info("download complete, starting upgrade", "version", latestVersion)

	// 4. Kick off upgrade in background goroutine.
	// Follows the same flow as the on-device Module Store:
	// extract tarball → chmod u+s shim → run post-update.sh → restart Move.
	go func() {
		// Wait for HTTP response to be sent.
		time.Sleep(2 * time.Second)

		app.setUpgradeStatus("Extracting update...")

		// Extract tarball. Use -o to ignore tarball ownership.
		// EXCLUDE bin/schwung-heal: overwriting it here (as ableton) strips its
		// setuid-root bit, after which it can no longer reboot, mirror the new
		// shim into /usr/lib, or install its own replacement. We preserve the
		// live setuid heal and stage the new one separately (below) for it to
		// install with privilege.
		// EXCLUDE host/version.txt too: it is BOTH the success marker and the
		// retry gate (handleSystemCheckUpdate early-returns "Already up to date"
		// when it equals the catalog's latest). The bulk extract commits it
		// atomically with the JS/shadow_ui, BEFORE the shim is mirrored — so if
		// the shim step later fails, the device reports the new version while
		// running the old shim, and every retry short-circuits without ever
		// re-attempting the mirror (a permanent, self-concealing failure). We
		// hold it back and place it only AFTER confirming the live shim matches
		// (below), so a half-applied update stays retryable.
		//
		// STAGED, then renamed into place (#474): the host tree carries the
		// chain dsp.so, the built-in modules and lib/*.so, all mapped in the
		// running MoveOriginal until the reboot this update ends in. A bulk
		// `tar -C basePath` rewrote them at their live inodes.
		if _, err := extractTarballAtomically(tarPath, app.basePath, true,
			"--strip-components=1", "--exclude=*/bin/schwung-heal",
			"--exclude=*/host/version.txt"); err != nil {
			app.setUpgradeStatus("Extract failed")
			app.logger.Error("extract failed", "err", err)
			return
		}

		// Stage the new schwung-heal as bin/schwung-heal.new. The live (still
		// setuid-root) heal installs it as root-owned 04755 on its next run
		// (hardcoded .new path in schwung-heal.c), so the helper self-updates
		// without ever losing its privilege.
		healStage := filepath.Join(app.basePath, "upgrade-heal")
		os.RemoveAll(healStage)
		if err := os.MkdirAll(healStage, 0755); err == nil {
			stageCmd := exec.Command("tar", "-xzof", tarPath, "-C", healStage,
				"--strip-components=2", "schwung/bin/schwung-heal")
			if output, err := stageCmd.CombinedOutput(); err != nil {
				app.logger.Warn("upgrade: staging new heal failed (keeping existing heal)",
					"err", err, "output", string(output))
			} else {
				if err := os.Rename(filepath.Join(healStage, "schwung-heal"),
					filepath.Join(app.basePath, "bin", "schwung-heal.new")); err != nil {
					app.logger.Warn("upgrade: could not stage heal.new", "err", err)
				}
			}
			os.RemoveAll(healStage)
		}

		app.setUpgradeStatus("Configuring...")

		// Belt-and-suspenders: set the setuid bit on the /data shim. The live
		// heal re-mirrors it to /usr/lib as root-owned 04755 below regardless.
		shimPath := filepath.Join(app.basePath, "schwung-shim.so")
		exec.Command("chmod", "u+s", shimPath).Run()

		// Run post-update.sh (symlinks, permissions, entrypoint update).
		postUpdate := filepath.Join(app.basePath, "scripts", "post-update.sh")
		postCmd := exec.Command("sh", postUpdate)
		postCmd.Dir = app.basePath
		if output, err := postCmd.CombinedOutput(); err != nil {
			app.setUpgradeStatus("Post-update failed")
			app.logger.Error("post-update failed", "err", err, "output", string(output))
		}

		// Mirror the shim NOW, synchronously, via the setuid heal — do not rely
		// on the later detached `heal --reboot` leg (whose reboot is historically
		// flaky) NOR on post-update.sh (a genuine tarball's post-update.sh does
		// not mirror). This is what makes the verify gate below meaningful: it
		// must run AFTER a real mirror attempt, not before. heal is setuid-root
		// and idempotent; if it can't escalate (missing/non-setuid/wrong owner)
		// the mirror fails and the verify catches it. No --reboot here — the
		// reboot stays with the detached leg / the user.
		healMirror := filepath.Join(app.basePath, "bin", "schwung-heal")
		if output, err := exec.Command(healMirror).CombinedOutput(); err != nil {
			app.logger.Warn("upgrade: synchronous heal mirror returned error (verify will catch a stale shim)",
				"err", err, "output", string(output))
		}

		// Gate version.txt on the live shim actually being mirrored: confirm the
		// /data and /usr/lib shims are byte-identical before stamping the version.
		// If the mirror did not take, leave version.txt at its OLD value so the
		// next Check Updates retries instead of falsely reporting success.
		shimData := filepath.Join(app.basePath, "schwung-shim.so")
		const shimLib = "/usr/lib/schwung-shim.so"
		if !filesIdentical(shimData, shimLib) {
			app.logger.Error("upgrade: live shim not mirrored — leaving version.txt at old value so the update stays retryable",
				"data", shimData, "lib", shimLib)
			app.setUpgradeStatus("Update incomplete — shim not activated. Reboot the device, then re-run Check Updates.")
			os.Remove(tarPath)
			return
		}

		// Mirror confirmed — NOW place the new version.txt (held back from the
		// bulk extract above). This is the last write, so version.txt only ever
		// advances once the live shim is current.
		verCmd := exec.Command("tar", "-xzof", tarPath, "-C", app.basePath,
			"--strip-components=1", "schwung/host/version.txt")
		if output, err := verCmd.CombinedOutput(); err != nil {
			app.logger.Warn("upgrade: could not place version.txt after mirror",
				"err", err, "output", string(output))
		}

		// Clean up tarball.
		os.Remove(tarPath)

		app.setUpgradeStatus("Update applied — restart device if it doesn't reboot")

		// Reboot the device. The legacy `killall MoveOriginal MoveLauncher`
		// path produced unsupervised orphans that froze the device 100% of
		// the time — same bug install.sh hit, fixed by switching to a real
		// reboot. shim-entrypoint.sh runs schwung-heal at boot which
		// mirrors the now-current /data shim into /usr/lib before
		// LD_PRELOAD takes over, so the new shim is what MoveOriginal
		// loads on the way back up.
		//
		// Also draw the "Rebooting Move..." overlay onto the device's
		// display first so the user sees explicit feedback during the
		// ~30-45s blank period.
		var frame [1024]byte
		msg := "Rebooting Move..."
		startX := (dispW - len(msg)*6) / 2
		if startX < 0 {
			startX = 0
		}
		renderText(frame[:], startX, 28, msg)
		_ = os.WriteFile(dispSHM, frame[:], 0644)

		// schwung-manager runs as ableton; reboot needs root. schwung-heal is
		// setuid-root and supports --reboot. Call it DIRECTLY (synchronously),
		// not as a backgrounded `sh -c "(... ) &"`: the orphaned subshell form
		// proved unreliable in practice (it didn't always reach reboot()), and
		// this goroutine already slept 2s after the HTTP response was sent, so
		// nothing needs the manager to stay responsive. Capture heal's output
		// so a non-reboot (e.g. a mirror error that sets heal's rc!=0, which
		// makes heal skip its own reboot) is diagnosable instead of a silent
		// stuck splash.
		heal := filepath.Join(app.basePath, "bin", "schwung-heal")
		healNew := heal + ".new"
		fi, statErr := os.Stat(heal)
		if statErr == nil && fi.Mode()&os.ModeSetuid != 0 {
			// Privileged live heal: installs the staged new heal as root-owned
			// 04755, mirrors the new shim to /usr/lib, then reboots.
			//
			// CRITICAL: launch heal in a fully DETACHED new session, not as a
			// plain child of this Go daemon. Verified on-device: `heal --reboot`
			// reboots reliably from a clean shell (ssh/nohup) but HANGS when run
			// as a direct child of schwung-manager — heal inherits the daemon's
			// session, signal state, and file descriptors and stalls before
			// reaching reboot(). Setsid + a clean stdio set (/dev/null in, log
			// file out) reproduces the working shell context. We Start() and do
			// not Wait(): heal reboots the box, so there is nothing to wait for,
			// and not waiting keeps the daemon out of heal's process group.
			rebootCmd := exec.Command(heal, "--reboot")
			rebootCmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
			if devnull, e := os.Open(os.DevNull); e == nil {
				rebootCmd.Stdin = devnull
			}
			if lf, e := os.Create(filepath.Join(app.basePath, "heal-reboot.log")); e == nil {
				rebootCmd.Stdout, rebootCmd.Stderr = lf, lf
			}
			if err := rebootCmd.Start(); err != nil {
				app.logger.Error("upgrade: failed to launch heal --reboot", "err", err)
				app.setUpgradeStatus("Update applied — reboot helper failed to launch; please restart the device")
			} else {
				_ = rebootCmd.Process.Release() // fully detach; don't reap/wait
				app.logger.Info("upgrade: heal --reboot launched (detached); device rebooting")
				app.setUpgradeStatus("Update applied — rebooting…")
			}
		} else {
			// No privileged heal — it's missing, or present but not setuid-root
			// (e.g. a device that never ran install.sh, or upgraded before this
			// fix). schwung-manager runs as ableton and cannot create a
			// setuid-root file, reboot, or write /usr/lib. Put the new heal file
			// in place (non-setuid) so it at least exists for install.sh to
			// bless, then tell the user how to finish.
			if _, nerr := os.Stat(healNew); nerr == nil {
				if err := os.Rename(healNew, heal); err != nil {
					app.logger.Warn("upgrade: could not place new heal", "err", err)
				}
			}
			if statErr != nil {
				app.logger.Error("upgrade: schwung-heal not installed — privileged steps skipped",
					"path", heal)
				app.setUpgradeStatus("Update staged — schwung-heal missing; run install.sh, then reboot")
			} else {
				app.logger.Error("upgrade: schwung-heal lacks setuid — privileged steps skipped",
					"path", heal, "mode", fi.Mode().String())
				app.setUpgradeStatus("Update staged — run install.sh, then reboot (heal not privileged)")
			}
		}
	}()

	// 5. Return inline HTML restarting page.
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.WriteHeader(http.StatusOK)
	app.setUpgradeStatus("Downloading...")

	fmt.Fprintf(w, `<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>Upgrading Schwung...</title>
<style>
  body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
         display: flex; justify-content: center; align-items: center; min-height: 100vh;
         margin: 0; background: #1a1a2e; color: #e0e0e0; }
  .container { text-align: center; max-width: 480px; padding: 2rem; }
  h1 { margin-bottom: 0.5rem; }
  .spinner { display: inline-block; width: 48px; height: 48px; border: 4px solid #444;
             border-top-color: #6c63ff; border-radius: 50%%;
             animation: spin 1s linear infinite; margin: 1.5rem 0; }
  @keyframes spin { to { transform: rotate(360deg); } }
  .status { color: #aaa; font-size: 0.9rem; }
  .steps { list-style: none; padding: 0; margin: 1rem 0; text-align: left; display: inline-block; }
  .steps li { padding: 0.25rem 0; color: #666; }
  .steps li.done { color: #4caf50; }
  .steps li.done::before { content: "\2713 "; }
  .steps li.active { color: #e0e0e0; }
  .steps li.active::before { content: "\25B6 "; color: #6c63ff; }
  .steps li.pending::before { content: "\25CB "; }
  #error { display: none; color: #ff6b6b; margin-top: 1rem; }
</style>
</head>
<body>
<div class="container">
  <h1>Upgrading to %s</h1>
  <div class="spinner"></div>
  <ul class="steps">
    <li id="s-download" class="active">Downloading update...</li>
    <li id="s-extract" class="pending">Extracting files</li>
    <li id="s-configure" class="pending">Configuring</li>
    <li id="s-restart" class="pending">Restart device to finish</li>
  </ul>
  <p id="error">The server did not come back. You may need to check the device manually.</p>
</div>
<script>
(function() {
  var start = Date.now();
  var timeout = 180000;
  var steps = {
    "Downloading...": "s-download",
    "Extracting update...": "s-extract",
    "Configuring...": "s-configure",
    "Update applied — restart device if it doesn't reboot": "s-restart"
  };
  var order = ["s-download", "s-extract", "s-configure", "s-restart"];
  var serverDown = false;

  function setStep(id) {
    var idx = order.indexOf(id);
    for (var i = 0; i < order.length; i++) {
      var el = document.getElementById(order[i]);
      if (i < idx) el.className = "done";
      else if (i === idx) el.className = "active";
      else el.className = "pending";
    }
  }

  function pollStatus() {
    fetch("/system/upgrade-status", {cache: "no-store"})
      .then(function(r) { return r.json(); })
      .then(function(data) {
        if (data.status && steps[data.status]) {
          setStep(steps[data.status]);
        }
      })
      .catch(function() {
        // Server went down — it's restarting
        if (!serverDown) {
          serverDown = true;
          for (var i = 0; i < order.length; i++) {
            document.getElementById(order[i]).className = "done";
          }
        }
      });
  }

  function pollReady() {
    if (Date.now() - start > timeout) {
      document.getElementById("error").style.display = "block";
      return;
    }
    fetch("/system", {method: "GET", cache: "no-store"})
      .then(function(r) { if (r.ok) window.location.href = "/system?flash=Upgrade+complete"; else setTimeout(pollReady, 2000); })
      .catch(function() { setTimeout(pollReady, 2000); });
  }

  setInterval(pollStatus, 1000);
  setTimeout(pollReady, 8000);
})();
</script>
</body>
</html>`, latestVersion)
}

func (app *App) handleSystemLogs(w http.ResponseWriter, r *http.Request) {
	logPath := filepath.Join(app.basePath, "debug.log")
	content, err := os.ReadFile(logPath)
	if err != nil {
		content = []byte("(no log file found)")
	}
	// Return last 200 lines.
	lines := strings.Split(string(content), "\n")
	if len(lines) > 200 {
		lines = lines[len(lines)-200:]
	}
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	fmt.Fprint(w, strings.Join(lines, "\n"))
}

// -- Help --

func (app *App) handleHelp(w http.ResponseWriter, r *http.Request) {
	var sections []HelpNode

	// Load main help_content.json (Schwung help).
	helpPath := filepath.Join(app.basePath, "shared", "help_content.json")
	if data, err := os.ReadFile(helpPath); err == nil {
		var hc HelpContent
		if json.Unmarshal(data, &hc) == nil {
			for _, s := range hc.Sections {
				// Skip "Move Manual" and "Notice" — only include Schwung help
				if s.Title == "Move Manual" || s.Title == "Notice" {
					continue
				}
				sections = append(sections, s)
			}
		}
	}

	// Scan installed modules for help.json files.
	installed := discoverInstalledModules(app.basePath)
	// Collect module help in a "Modules" section.
	var moduleHelp []HelpNode
	// Sort module IDs for stable ordering.
	ids := make([]string, 0, len(installed))
	for id := range installed {
		ids = append(ids, id)
	}
	sort.Strings(ids)
	for _, id := range ids {
		mod := installed[id]
		modDir := app.findModuleDir(id)
		if modDir == "" {
			continue
		}
		helpFile := filepath.Join(modDir, "help.json")
		data, err := os.ReadFile(helpFile)
		if err != nil {
			continue
		}
		var node HelpNode
		if json.Unmarshal(data, &node) == nil {
			// Use the module's display name if the help title matches
			if node.Title == "" {
				node.Title = mod.Name
			}
			moduleHelp = append(moduleHelp, node)
		}
	}
	if len(moduleHelp) > 0 {
		sections = append(sections, HelpNode{
			Title:    "Modules",
			Children: moduleHelp,
		})
	}

	data := map[string]any{
		"Title":    "Help",
		"Sections": sections,
		"Active":   "help",
	}
	app.render(w, r, "help.html", data)
}

// -- Install --

func (app *App) handleInstallPage(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	cat, _ := app.catalogSvc.Fetch()
	var mod *CatalogModule
	if cat != nil {
		for i := range cat.Modules {
			if cat.Modules[i].ID == id {
				mod = &cat.Modules[i]
				break
			}
		}
	}
	if mod == nil {
		http.NotFound(w, r)
		return
	}
	installed := discoverInstalledModules(app.basePath)
	data := map[string]any{
		"Title":     "Install " + mod.Name,
		"Module":    mod,
		"Installed": installed,
		"Active":    "modules",
	}
	app.render(w, r, "install.html", data)
}

func (app *App) handleInstallAction(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	mod := app.findCatalogModule(id)
	if mod == nil {
		http.Redirect(w, r, "/modules?flash=Module+not+found:+"+id, http.StatusSeeOther)
		return
	}
	if err := app.installModule(mod); err != nil {
		app.logger.Error("install failed", "id", id, "err", err)
		http.Redirect(w, r, "/modules/"+id+"?flash=Install+failed:+"+err.Error(), http.StatusSeeOther)
		return
	}
	http.Redirect(w, r, "/modules/"+id+"?flash="+mod.Name+"+installed+successfully"+app.serviceFlashSuffix(id), http.StatusSeeOther)
}

// -- Download --

const (
	webstreamBinDir = "/data/UserData/schwung/modules/sound_generators/webstream/bin"
	downloadOutDir  = "/data/UserData/UserLibrary/Samples/Schwung/Webstream"
)

func (app *App) handleDownloadPage(w http.ResponseWriter, r *http.Request) {
	urlParam := r.URL.Query().Get("url")
	titleParam := r.URL.Query().Get("title")
	data := map[string]any{
		"Title":     "Download",
		"Active":    "download",
		"URL":       urlParam,
		"FileTitle": titleParam,
		"AutoStart": urlParam != "",
	}
	app.render(w, r, "download.html", data)
}

func (app *App) handleAPIDownload(w http.ResponseWriter, r *http.Request) {
	var req struct {
		URL   string `json:"url"`
		Title string `json:"title"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	if req.URL == "" {
		http.Error(w, "missing url", http.StatusBadRequest)
		return
	}

	job := &downloadJob{
		ID:    fmt.Sprintf("%d", time.Now().UnixNano()),
		State: "downloading",
	}
	app.downloadMu.Lock()
	app.downloadJobs[job.ID] = job
	app.downloadMu.Unlock()

	go app.runDownload(job, req.URL, req.Title)

	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(map[string]string{"job_id": job.ID})
}

// sanitizeFilename returns a safe filename derived from title, replacing
// dangerous characters and falling back to "download" if the result is empty.
func sanitizeFilename(title string) string {
	name := title
	if name == "" {
		name = "download"
	}
	for _, ch := range []string{"/", "\\", ":", "*", "?", "\"", "<", ">", "|"} {
		name = strings.ReplaceAll(name, ch, "_")
	}
	name = strings.TrimRight(name, " .")
	if name == "" {
		name = "download"
	}
	return name
}

func (app *App) runDownload(job *downloadJob, url, title string) {
	// Schedule cleanup of the job entry after it reaches a terminal state.
	defer func() {
		go func() {
			time.Sleep(10 * time.Minute)
			app.downloadMu.Lock()
			delete(app.downloadJobs, job.ID)
			app.downloadMu.Unlock()
		}()
	}()

	// Validate URL scheme and reject shell-injection characters.
	if !strings.HasPrefix(url, "http://") && !strings.HasPrefix(url, "https://") {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "Invalid URL scheme"
		app.downloadMu.Unlock()
		return
	}
	if strings.ContainsAny(url, "`\x00\n\r") || strings.Contains(url, "$(") {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "Invalid URL characters"
		app.downloadMu.Unlock()
		return
	}

	if err := os.MkdirAll(downloadOutDir, 0755); err != nil {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "mkdir: " + err.Error()
		app.downloadMu.Unlock()
		return
	}

	// If no title provided, resolve it via yt-dlp --get-title.
	if title == "" {
		app.downloadMu.Lock()
		job.Message = "Resolving title..."
		app.downloadMu.Unlock()

		ytdlpBin := filepath.Join(webstreamBinDir, "yt-dlp")
		titleCtx, titleCancel := context.WithTimeout(context.Background(), 15*time.Second)
		defer titleCancel()
		titleCmd := exec.CommandContext(titleCtx, ytdlpBin, "--no-playlist", "--get-title", url)
		if out, err := titleCmd.Output(); err == nil {
			title = strings.TrimSpace(string(out))
		}
	}
	if title != "" {
		app.downloadMu.Lock()
		job.Title = title
		app.downloadMu.Unlock()
	}

	name := sanitizeFilename(title)

	// Deduplicate.
	outPath := filepath.Join(downloadOutDir, name+".wav")
	if _, err := os.Stat(outPath); err == nil {
		for i := 2; i <= 99; i++ {
			candidate := filepath.Join(downloadOutDir, fmt.Sprintf("%s (%d).wav", name, i))
			if _, err := os.Stat(candidate); os.IsNotExist(err) {
				outPath = candidate
				break
			}
		}
	}
	if _, err := os.Stat(outPath); err == nil {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "Too many files with same name"
		app.downloadMu.Unlock()
		return
	}

	ytdlp := filepath.Join(webstreamBinDir, "yt-dlp")
	ffmpeg := filepath.Join(webstreamBinDir, "ffmpeg")

	app.downloadMu.Lock()
	job.Message = "Downloading and converting to WAV..."
	app.downloadMu.Unlock()

	cmdStr := fmt.Sprintf(
		`%q --no-playlist -f "bestaudio[ext=m4a]/bestaudio" -o - %q 2>/dev/null | %q -hide_banner -loglevel warning -i pipe:0 -vn -sn -dn -af "aresample=44100" -ac 2 -ar 44100 %q -y 2>/dev/null`,
		ytdlp, url, ffmpeg, outPath,
	)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
	defer cancel()
	cmd := exec.CommandContext(ctx, "sh", "-c", cmdStr)
	if err := cmd.Run(); err != nil {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "download failed: " + err.Error()
		app.downloadMu.Unlock()
		return
	}

	app.downloadMu.Lock()
	job.Message = "Verifying output..."
	app.downloadMu.Unlock()

	// Verify output.
	info, err := os.Stat(outPath)
	if err != nil || info.Size() <= 44 {
		app.downloadMu.Lock()
		job.State = "error"
		job.Error = "output file missing or too small"
		app.downloadMu.Unlock()
		return
	}

	app.downloadMu.Lock()
	job.State = "done"
	job.Path = outPath
	job.Message = "Saved: " + filepath.Base(outPath)
	app.downloadMu.Unlock()
}

func (app *App) handleAPIDownloadStatus(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	app.downloadMu.Lock()
	job, ok := app.downloadJobs[id]
	app.downloadMu.Unlock()
	if !ok {
		http.Error(w, "not found", http.StatusNotFound)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(job)
}

func (app *App) handleAPIOpenInTool(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FilePath string `json:"file_path"`
		ToolID   string `json:"tool_id"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	if req.FilePath == "" || req.ToolID == "" {
		http.Error(w, "missing file_path or tool_id", http.StatusBadRequest)
		return
	}
	if !strings.HasPrefix(req.FilePath, "/data/UserData/") {
		http.Error(w, `{"error":"invalid file path"}`, http.StatusBadRequest)
		return
	}

	cmdPath := filepath.Join(app.basePath, "open_tool_cmd.json")
	payload, _ := json.Marshal(map[string]string{
		"file_path": req.FilePath,
		"tool_id":   req.ToolID,
	})
	if err := os.WriteFile(cmdPath, payload, 0644); err != nil {
		http.Error(w, "write failed: "+err.Error(), http.StatusInternalServerError)
		return
	}

	if shm := app.control(); shm != nil {
		shm.SetOpenToolCmd(openToolCmdOpen)
	} else {
		app.logger.Warn("open-in-tool: shared memory not available, tool command may not be delivered")
	}

	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(map[string]bool{"ok": true})
}

// -- Remote UI --

func (app *App) handleRemoteUI(w http.ResponseWriter, r *http.Request) {
	app.render(w, r, "remote_ui.html", map[string]any{
		"Title":  "Remote UI",
		"Active": "remote-ui",
	})
}

// handleModuleWebUIAsset serves static files from a module's install directory.
// Used by custom module web UIs loaded in an iframe on the Remote UI page.
func (app *App) handleModuleWebUIAsset(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	fp := r.PathValue("filepath")

	// Validate module ID and filepath to prevent directory traversal.
	if id == "" || fp == "" ||
		strings.Contains(id, "..") || strings.Contains(id, "/") || strings.Contains(id, "\\") ||
		strings.Contains(fp, "..") {
		http.NotFound(w, r)
		return
	}

	modDir := app.findModuleDir(id)
	if modDir == "" {
		http.NotFound(w, r)
		return
	}

	fullPath := filepath.Join(modDir, fp)

	// Ensure resolved path is within the module directory.
	resolved, err := filepath.EvalSymlinks(fullPath)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	resolvedDir, err := filepath.EvalSymlinks(modDir)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	if !strings.HasPrefix(resolved, resolvedDir+string(filepath.Separator)) && resolved != resolvedDir {
		http.NotFound(w, r)
		return
	}

	// Only serve files, not directories.
	info, err := os.Stat(fullPath)
	if err != nil || info.IsDir() {
		http.NotFound(w, r)
		return
	}

	// Module web UIs are intentionally embedded in the Remote UI page's
	// same-origin iframe (see remote_ui.go / static/remote-ui.js). The global
	// SecurityHeaders middleware sets X-Frame-Options: DENY, which would block
	// that embed and leave a blank/error iframe. Relax it to SAMEORIGIN for
	// these assets only — cross-origin framing (clickjacking) is still denied.
	w.Header().Set("X-Frame-Options", "SAMEORIGIN")

	// Module UIs change when a module is updated/reinstalled, and a stale cached
	// response would also pin stale security headers in the browser. Never cache.
	w.Header().Set("Cache-Control", "no-store")

	// NOT http.ServeFile: it redirects any request whose path ends in
	// "/index.html" to "./", the browser then asks for the directory, and the
	// directory check above answers 404 -- so a module whose page is named
	// index.html (web_ui "assets/index.html", say) could never be opened.
	// ServeContent serves the file it is handed and keeps what ServeFile gave
	// us here: the content type from the name, Range and conditional requests.
	f, err := os.Open(fullPath)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	defer f.Close()
	http.ServeContent(w, r, info.Name(), info.ModTime(), f)
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

// buildHandler wraps the routes in the middleware chain. Outermost first:
// SecurityHeaders, sign-in, body limits, CSRF, path checks, routes.
//
// Sign-in comes before CSRF so that no body is read for a request that is
// not signed in: CSRF may parse a form to find its token. /login and /static
// are exempt from sign-in, so CSRF still runs for them and the login page's
// GET gets its csrf_token cookie. WebSocket paths bypass CSRF (upgrades don't
// carry tokens). auth_wiring_test.go drives this chain end to end.
func buildHandler(app *App, mux http.Handler, allowedRoots []string) http.Handler {
	handler := mux
	handler = middleware.PathTraversalProtection(allowedRoots)(handler)
	handler = middleware.CSRFProtectionWithExemptions(handler, []string{"/ws/"})
	handler = limitBodies(handler)
	handler = app.auth.Middleware(handler)
	handler = middleware.SecurityHeaders(handler)
	return handler
}

func main() {
	// Move's /tmp is on the root filesystem which is nearly always full.
	// Go's multipart parser writes temp files to os.TempDir() (/tmp by default),
	// so large uploads (e.g. soundfonts) fail and surface as "invalid CSRF token".
	// Redirect temp files to /data/UserData/ which has space.
	tmpDir := "/data/UserData/schwung/.tmp"
	if info, err := os.Stat("/data/UserData"); err == nil && info.IsDir() {
		os.RemoveAll(tmpDir) // clear stale temp files from previous runs
		os.MkdirAll(tmpDir, 0755)
		os.Setenv("TMPDIR", tmpDir)
	}

	port := flag.Int("port", 7700, "HTTP listen port")
	roots := flag.String("roots", "/data/UserData/", "Comma-separated allowed filesystem roots")
	catalogURL := flag.String("catalog-url",
		"https://raw.githubusercontent.com/charlesvestal/schwung/main/module-catalog.json",
		"URL for the module catalog JSON")
	releaseMetaURL := flag.String("release-meta-url", "",
		"Override the release-metadata.json URL (default: the catalog site). "+
			"Lets update detection be exercised against a fixture.")
	displayBackend := flag.String("display-backend", "127.0.0.1:7681", "Address of display server")
	moveAPI := flag.String("move-api", "http://127.0.0.1", "Move Manager's API, for sign-in")
	// Deprecated flags — accepted but ignored for backwards compatibility with old entrypoints.
	flag.String("move-backend", "", "(deprecated, ignored)")
	flag.String("schwung-host", "", "(deprecated, ignored)")
	flag.Parse()

	logger := slog.New(slog.NewTextHandler(os.Stdout, &slog.HandlerOptions{Level: slog.LevelInfo}))
	slog.SetDefault(logger)

	allowedRoots := strings.Split(*roots, ",")
	for i := range allowedRoots {
		allowedRoots[i] = strings.TrimSpace(allowedRoots[i])
	}

	// Determine Schwung base path.
	basePath := "/data/UserData/schwung"
	for _, r := range allowedRoots {
		candidate := filepath.Join(r, "schwung")
		if info, err := os.Stat(candidate); err == nil && info.IsDir() {
			basePath = candidate
			break
		}
	}

	tmpl, err := loadTemplates()
	if err != nil {
		logger.Error("failed to load templates", "err", err)
		os.Exit(1)
	}

	shm := OpenShmConfig()
	if shm != nil {
		logger.Info("shared memory config: connected")
	} else {
		logger.Info("shared memory config: not available (not on device)")
	}

	perfShm := OpenPerfShm()
	if perfShm != nil {
		logger.Info("perf snapshot shm: connected")
	} else {
		logger.Info("perf snapshot shm: not available (shim not running, or not on device)")
	}

	webSetRing := OpenShmWebParamSetRing()
	if webSetRing != nil {
		logger.Info("web param set ring: connected")
	} else {
		logger.Info("web param set ring: not available (not on device)")
	}

	app := &App{
		tmpl:         tmpl,
		fileSvc:      &FileService{AllowedRoots: allowedRoots},
		catalogSvc:   NewCatalogService(*catalogURL, *releaseMetaURL, basePath),
		channelPref:  NewChannelPref(basePath),
		basePath:     basePath,
		logger:       logger,
		shm:          shm,
		perfShm:      perfShm,
		cpuSampler:   newCPUSampler(),
		downloadJobs: make(map[string]*downloadJob),
		auth:         NewAuthGate(NewMoveAuthClient(*moveAPI), filepath.Join(basePath, "manager_auth_off")),
	}

	// Check once at start that Move refuses a token it never issued; see
	// MoveChecksTokens. Later checks happen on cache misses.
	go app.auth.MoveChecksTokens(context.Background())

	app.auth.ShowMoveScreen = func() {
		if shm := app.control(); shm != nil {
			shm.SetOpenToolCmd(openToolCmdShowMoveScreen)
		}
	}

	// Clear any stale upgrade_status from a previous upgrade that
	// didn't clean up (e.g., the old manager was killed mid-upgrade).
	app.setUpgradeStatus("")

	// Self-heal stale shim/entrypoint. On-device update paths run as ableton
	// and silently fail post-update.sh's /usr/lib/ + /opt/move/ writes, so
	// users who upgraded host on-device end up with new files in /data/.../
	// but stale ones at the OS-level locations. We run as root via the
	// entrypoint, so we can finish the install and reboot once.
	app.healShimIfStale()

	// Make the boot registry agree with what is on disk before anything can
	// install, uninstall, or boot off a stale row. Never fails startup — a
	// refused target just gets no picker row, logged.
	if err := app.reconcileBootTargets(); err != nil {
		app.logger.Warn("boot target reconcile at startup", "err", err)
	}

	// Module services: adopt the ones still running from the last manager,
	// then start the enabled ones. On exit they are left running.
	app.services = NewServiceManager(basePath, logger)
	app.services.StartAll()
	defer app.services.Detach()

	mux := http.NewServeMux()

	// Static files.
	staticSub, _ := fs.Sub(staticFS, "static")
	mux.Handle("GET /static/", http.StripPrefix("/static/", http.FileServer(http.FS(staticSub))))

	// Home.
	mux.HandleFunc("GET /{$}", app.handleHome)

	// Sign-in (Move Manager's code flow). Exempt from the gate itself.
	mux.HandleFunc("GET /login", app.handleLogin)
	mux.HandleFunc("POST /login/challenge", app.handleLoginChallenge)
	mux.HandleFunc("POST /login/code", app.handleLoginCode)

	// Modules.
	mux.HandleFunc("GET /modules", app.handleModules)
	mux.HandleFunc("GET /modules/{id}", app.handleModuleDetail)
	mux.HandleFunc("POST /modules/{id}/install", app.handleModuleInstall)
	mux.HandleFunc("POST /modules/{id}/uninstall", app.handleModuleUninstall)
	mux.HandleFunc("POST /modules/{id}/update", app.handleModuleUpdate)
	mux.HandleFunc("POST /modules/update-all", app.handleModuleUpdateAll)
	mux.HandleFunc("POST /modules/install-all", app.handleModuleInstallAll)
	mux.HandleFunc("POST /modules/install-custom", app.handleCustomInstall)
	mux.HandleFunc("POST /modules/channel", app.handleModulesChannelSet)

	// Module assets.
	mux.HandleFunc("GET /modules/{id}/assets", app.handleModuleAssets)
	mux.HandleFunc("POST /modules/{id}/assets/upload", app.handleModuleAssetUpload)
	mux.HandleFunc("POST /modules/{id}/assets/upload/{filename}", app.handleModuleAssetUploadSlot)
	mux.HandleFunc("POST /modules/{id}/assets/delete/{filename}", app.handleModuleAssetDelete)

	// API (JSON).
	mux.HandleFunc("GET /api/modules", app.handleAPIModules)
	mux.HandleFunc("GET /api/slot-modules", app.handleAPISlotModules)

	// Clip-state debug (see clip_debug.go).
	mux.HandleFunc("GET /clip-state", app.handleClipState)
	mux.HandleFunc("GET /api/clip-state", app.handleAPIClipState)
	mux.HandleFunc("POST /clip-state/arm", app.handleClipStateArm)
	mux.HandleFunc("POST /api/modules/{id}/install", app.handleAPIModuleInstall)

	// Files.
	mux.HandleFunc("GET /files", app.handleFiles)
	mux.HandleFunc("POST /files/upload", app.handleFileUpload)
	mux.HandleFunc("GET /files/download", app.handleFileDownload)
	mux.HandleFunc("POST /files/mkdir", app.handleFileMkdir)
	mux.HandleFunc("POST /files/rename", app.handleFileRename)
	mux.HandleFunc("POST /files/delete", app.handleFileDelete)

	// Config.
	mux.HandleFunc("GET /config", app.handleConfig)
	mux.HandleFunc("GET /config/values", app.handleConfigValues)
	mux.HandleFunc("POST /config/set", app.handleConfigSetSetting)

	// Per-module settings live inline on the module detail page
	// (/modules/{id}). These endpoints are the JSON read/write
	// API the page polls and posts to. Values and secrets are
	// stored inside the module's install directory.
	mux.HandleFunc("GET /modules/{id}/settings/values", app.handleConfigModuleValues)
	mux.HandleFunc("POST /modules/{id}/settings/set", app.handleConfigModuleSet)
	mux.HandleFunc("POST /modules/{id}/settings/clear", app.handleConfigModuleClearSecret)

	// Boot — the picker's rows, from the web UI. See docs/BOOT_TARGETS.md.
	// Module services: the API and the module page's buttons.
	app.registerServiceRoutes(mux)

	mux.HandleFunc("GET /boot", app.handleBoot)
	mux.HandleFunc("POST /boot/default", app.handleBootSetDefault)

	mux.HandleFunc("GET /platforms", app.handlePlatforms)
	mux.HandleFunc("POST /platforms/{id}/install", app.handlePlatformInstall)
	mux.HandleFunc("POST /platforms/{id}/update", app.handlePlatformInstall) // install IS update
	mux.HandleFunc("POST /platforms/{id}/uninstall", app.handlePlatformUninstall)

	// System.
	mux.HandleFunc("GET /system", app.handleSystem)
	mux.HandleFunc("GET /system/repair", app.handleSystemRepair)
	mux.HandleFunc("POST /system/repair/recheck", app.handleSystemRepairRecheck)
	mux.HandleFunc("POST /system/check-update", app.handleSystemCheckUpdate)
	mux.HandleFunc("POST /system/upgrade", app.handleSystemUpgrade)
	mux.HandleFunc("GET /system/upgrade-status", app.handleUpgradeStatus)
	mux.HandleFunc("GET /system/logs", app.handleSystemLogs)

	// CPU page. The page itself samples nothing; the [Measure CPU] button swaps
	// in a fragment that carries its own hx-trigger, so polling lives entirely
	// in the browser and stops when the tab closes.
	mux.HandleFunc("GET /system/cpu", app.handleSystemCPU)
	mux.HandleFunc("GET /system/cpu/values", app.handleSystemCPUValues)
	mux.HandleFunc("GET /system/cpu/idle", app.handleSystemCPUIdle)

	// Help.
	mux.HandleFunc("GET /help", app.handleHelp)

	// Controls: the set's Custom surface pages and CC map (controls.go)
	mux.HandleFunc("GET /set-pages", app.handleSetPages)
	mux.HandleFunc("GET /api/set-pages", app.handleSetPagesRead)
	mux.HandleFunc("POST /api/set-pages", app.handleSetPagesSave)
	mux.HandleFunc("GET /controls", app.handleControls)
	mux.HandleFunc("GET /api/controls", app.handleControlsGet)
	mux.HandleFunc("PUT /api/controls", app.handleControlsPut)
	mux.HandleFunc("GET /api/controls/params", app.handleControlsParams)
	mux.HandleFunc("GET /controls/js/{path...}", app.handleControlsJS)

	// Remote UI.
	mux.HandleFunc("GET /remote-ui", app.handleRemoteUI)

	// Install.
	mux.HandleFunc("GET /install/{id}", app.handleInstallPage)
	mux.HandleFunc("POST /install/{id}", app.handleInstallAction)

	// Download.
	mux.HandleFunc("GET /download", app.handleDownloadPage)
	mux.HandleFunc("POST /api/download", app.handleAPIDownload)
	mux.HandleFunc("GET /api/download/status/{id}", app.handleAPIDownloadStatus)
	mux.HandleFunc("POST /api/open-in-tool", app.handleAPIOpenInTool)
	mux.HandleFunc("POST /api/show-rebooting", app.handleShowRebooting)

	// Graceful shutdown context — created early so RemoteUI can use it.
	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	// Remote UI WebSocket (app.params() may be nil — lazy connect when Move starts).
	remoteUI := NewRemoteUI(app, webSetRing, app.basePath, logger)
	remoteUI.Start(ctx)
	mux.Handle("GET /ws/remote-ui", remoteUI)

	// Module web UI assets (custom web_ui.html and related files).
	mux.HandleFunc("GET /api/remote-ui/module-assets/{id}/{filepath...}", app.handleModuleWebUIAsset)

	// Display server proxy (/stream-auto and /stream-e16).
	displayProxy := &httputil.ReverseProxy{
		Director: func(req *http.Request) {
			req.URL.Scheme = "http"
			req.URL.Host = *displayBackend
		},
		FlushInterval: -1,
		ErrorHandler: func(w http.ResponseWriter, r *http.Request, err error) {
			logger.Error("display proxy error", "err", err, "path", r.URL.Path)
			http.Error(w, "Display server unavailable", http.StatusBadGateway)
		},
	}
	// /mirror is the manager's own page (static/mirror.html): the screen plus
	// the control surface, over ONE display-server stream. display-server
	// listens on 127.0.0.1 only, so its built-in page on :7681 answers only
	// on the device; from the network every stream goes through here.
	mux.HandleFunc("GET /mirror", app.handleMirror)
	mux.HandleFunc("GET /mirror/", app.handleMirror)
	// THE STREAMS ARE ENDLESS, so the server WriteTimeout (60 s) must not apply
	// to them: Go enforces it on every response, and it cut each mirror feed
	// once a minute -- the page froze until the EventSource reconnected. The
	// deadline is lifted for these two routes only.
	streamProxy := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_ = http.NewResponseController(w).SetWriteDeadline(time.Time{})
		displayProxy.ServeHTTP(w, r)
	})
	mux.Handle("GET /stream-auto", streamProxy)
	// The OXI E16 mirror (display_server /stream-e16), shown under Move's
	// screen on /mirror while an E16 is live.
	mux.Handle("GET /stream-e16", streamProxy)

	handler := buildHandler(app, mux, allowedRoots)

	// Never bind port 80 — old entrypoints may pass -port 80 but we must not
	// interfere with stock MoveWebService.
	if *port == 80 {
		logger.Warn("port 80 requested (old entrypoint), overriding to 7700")
		*port = 7700
	}

	// Silence Go's default http.Server error logger to avoid log spam from
	// transient connection errors (broken pipes, TLS probes, etc.).
	discardLog := log.New(io.Discard, "", 0)

	addr := fmt.Sprintf(":%d", *port)
	srv := &http.Server{
		Addr:         addr,
		Handler:      handler,
		ReadTimeout:  30 * time.Second,
		WriteTimeout: 60 * time.Second,
		IdleTimeout:  120 * time.Second,
		ErrorLog:     discardLog,
	}

	go func() {
		const maxRetries = 5
		for attempt := 0; ; attempt++ {
			logger.Info("starting schwung-manager", "addr", addr)
			err := srv.ListenAndServe()
			if err == http.ErrServerClosed {
				return
			}
			if err != nil {
				if attempt >= maxRetries {
					logger.Error("server bind failed, giving up after retries", "err", err, "attempts", attempt+1)
					os.Exit(1)
				}
				logger.Error("server bind failed, retrying in 3s", "err", err, "attempt", attempt+1)
				time.Sleep(3 * time.Second)
				srv = &http.Server{
					Addr:         addr,
					Handler:      handler,
					ReadTimeout:  30 * time.Second,
					WriteTimeout: 60 * time.Second,
					IdleTimeout:  120 * time.Second,
					ErrorLog:     discardLog,
				}
				continue
			}
		}
	}()

	<-ctx.Done()
	logger.Info("shutting down")

	shutdownCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	if err := srv.Shutdown(shutdownCtx); err != nil {
		logger.Error("shutdown error", "err", err)
	}
	logger.Info("stopped")
}
