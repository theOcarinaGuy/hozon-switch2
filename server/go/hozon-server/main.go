// hozon-server — the PC end of Hozon: exposes save folders over HTTP so the
// Switch .nro can read and write them without Syncthing (which cannot run on
// the console). One static binary, no runtime.
//
// API (every request needs header  X-Hozon-Token: <token>):
//
//	GET    /v1/ping                     -> "hozon 1"
//	GET    /v1/manifest/<root>          -> one line per file: sha256 \t size \t mtime \t path
//	GET    /v1/file/<root>/<path>       -> file bytes
//	PUT    /v1/file/<root>/<path>       body = bytes, X-Hozon-Base: <sha256|none>
//	DELETE /v1/file/<root>/<path>       header X-Hozon-Base: <sha256>
//
// PUT and DELETE are compare-and-swap: they only go through if the file on disk
// still has the hash in X-Hozon-Base, otherwise 409 + the current hash. Whatever
// gets overwritten or deleted is copied to the history folder first.
package main

import (
	"bufio"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

const (
	maxBody     = 1 << 30
	cachePrune  = time.Hour
	defaultPort = 30028
)

// ---------------------------------------------------------------- config

type roots map[string]string

func (r *roots) String() string {
	var parts []string
	for k, v := range *r {
		parts = append(parts, k+"="+v)
	}
	sort.Strings(parts)
	return strings.Join(parts, ",")
}

func (r *roots) Set(s string) error {
	for _, kv := range strings.Split(s, ",") {
		kv = strings.TrimSpace(kv)
		if kv == "" {
			continue
		}
		i := strings.IndexByte(kv, '=')
		if i <= 0 {
			return fmt.Errorf("root must be name=path, got %q", kv)
		}
		(*r)[kv[:i]] = kv[i+1:]
	}
	return nil
}

var (
	flagRoots  = roots{}
	flagToken  = flag.String("token", "", "shared token (or HOZON_TOKEN)")
	flagPort   = flag.Int("port", 0, "port to listen on (or HOZON_PORT)")
	flagListen = flag.String("listen", "", "address to bind (or HOZON_LISTEN)")
	flagHist   = flag.String("history", "", "history folder (or HOZON_HISTORY)")
	flagTmp    = flag.String("tmp", "", "temp folder for uploads (or HOZON_TMP)")
	flagDays   = flag.Int("history-days", 0, "prune history older than N days, 0 = never (or HOZON_HISTORY_DAYS)")
	flagSetup  = flag.Bool("setup", false, "interactive: find folders, make hozon.ini, then serve")
	flagVer    = flag.Bool("version", false, "print the version")
)

func env(key, def string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return def
}

func envInt(key string, def int) int {
	if v := os.Getenv(key); v != "" {
		var n int
		if _, err := fmt.Sscanf(v, "%d", &n); err == nil {
			return n
		}
	}
	return def
}

// ---------------------------------------------------------------- server

type server struct {
	roots       roots
	token       string
	history     string
	tmp         string
	historyDays int

	writeMu sync.Mutex

	cacheMu sync.Mutex
	cache   map[string]cachedHash // abs path -> (size, mtime, sha)

	pruneMu   sync.Mutex
	lastPrune time.Time
}

type cachedHash struct {
	size  int64
	mtime int64
	sha   string
}

func ignored(name string) bool {
	return name == ".stfolder" || name == ".stversions" || name == ".stignore" ||
		strings.HasPrefix(name, ".stfolder.removed-") ||
		strings.HasPrefix(name, ".syncthing.") ||
		strings.HasPrefix(name, "~syncthing~") ||
		strings.Contains(name, ".sync-conflict-") ||
		strings.HasPrefix(name, ".hozon")
}

func (s *server) cachedSHA(path string) (string, error) {
	st, err := os.Stat(path)
	if err != nil {
		return "", err
	}
	key := path
	size, mtime := st.Size(), st.ModTime().UnixNano()

	s.cacheMu.Lock()
	if c, ok := s.cache[key]; ok && c.size == size && c.mtime == mtime {
		s.cacheMu.Unlock()
		return c.sha, nil
	}
	s.cacheMu.Unlock()

	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	h := sha256.New()
	_, err = io.Copy(h, f)
	f.Close()
	if err != nil {
		return "", err
	}
	sha := hex.EncodeToString(h.Sum(nil))
	s.cacheMu.Lock()
	s.cache[key] = cachedHash{size: size, mtime: mtime, sha: sha}
	s.cacheMu.Unlock()
	return sha, nil
}

func currentSHA(path string) string {
	st, err := os.Stat(path)
	if err != nil {
		return "none"
	}
	if !st.Mode().IsRegular() {
		return "notafile"
	}
	s := sha256.New()
	f, err := os.Open(path)
	if err != nil {
		return "none"
	}
	defer f.Close()
	if _, err := io.Copy(s, f); err != nil {
		return "none"
	}
	return hex.EncodeToString(s.Sum(nil))
}

// resolve maps <root>/<rel> to a real path, refusing anything that escapes the root.
func (s *server) resolve(root, rel string) (string, bool) {
	base, ok := s.roots[root]
	if !ok {
		return "", false
	}
	rel = strings.Trim(rel, "/")
	if rel == "" {
		return "", false
	}
	parts := strings.Split(rel, "/")
	for _, p := range parts {
		if p == "" || p == "." || p == ".." || strings.ContainsAny(p, "\\\t\n") || ignored(p) {
			return "", false
		}
	}
	baseReal, err := filepath.EvalSymlinks(base)
	if err != nil {
		return "", false
	}
	full := filepath.Join(append([]string{base}, parts...)...)
	sep := string(os.PathSeparator)
	if full != base && !strings.HasPrefix(full, base+sep) {
		return "", false
	}
	if real, err := filepath.EvalSymlinks(full); err == nil {
		if real != baseReal && !strings.HasPrefix(real, baseReal+sep) {
			return "", false
		}
		full = real
	} else {
		parent := filepath.Dir(full)
		if rp, err := filepath.EvalSymlinks(parent); err == nil {
			if rp != baseReal && !strings.HasPrefix(rp, baseReal+sep) {
				return "", false
			}
		}
	}
	return full, true
}

func (s *server) backup(root, rel, full string) {
	stamp := time.Now().UTC().Format("20060102-150405")
	nonce := make([]byte, 3)
	rand.Read(nonce)
	dest := filepath.Join(s.history, root, rel+"."+stamp+"-"+hex.EncodeToString(nonce))
	if err := os.MkdirAll(filepath.Dir(dest), 0o755); err != nil {
		log.Printf("history: mkdir %v", err)
		return
	}
	if err := copyFile(full, dest); err != nil {
		log.Printf("history: %v", err)
		return
	}
	s.pruneHistory()
}

func (s *server) pruneHistory() {
	if s.historyDays <= 0 {
		return
	}
	s.pruneMu.Lock()
	defer s.pruneMu.Unlock()
	if time.Since(s.lastPrune) < cachePrune {
		return
	}
	s.lastPrune = time.Now()
	cutoff := time.Now().AddDate(0, 0, -s.historyDays)
	filepath.Walk(s.history, func(path string, info os.FileInfo, err error) error {
		if err != nil || info == nil || info.IsDir() {
			return nil
		}
		if info.ModTime().Before(cutoff) {
			os.Remove(path)
		}
		return nil
	})
}

func copyFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	return out.Close()
}

// ---------------------------------------------------------------- handlers

func (s *server) route(w http.ResponseWriter, r *http.Request) []string {
	given := r.Header.Get("X-Hozon-Token")
	if s.token == "" || subtle.ConstantTimeCompare([]byte(given), []byte(s.token)) != 1 {
		http.Error(w, "bad token\n", http.StatusUnauthorized)
		return nil
	}
	escaped := r.URL.EscapedPath()
	parts := []string{}
	for _, p := range strings.Split(escaped, "/") {
		if p == "" {
			continue
		}
		if u, err := url.PathUnescape(p); err == nil {
			p = u
		}
		parts = append(parts, p)
	}
	return parts
}

func (s *server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	parts := s.route(w, r)
	if parts == nil {
		return
	}
	if len(parts) == 2 && parts[0] == "v1" && parts[1] == "ping" {
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		fmt.Fprint(w, "hozon 1\n")
		return
	}
	switch {
	case len(parts) == 3 && parts[0] == "v1" && parts[1] == "manifest" && r.Method == http.MethodGet:
		s.manifest(w, parts[2])
	case len(parts) >= 4 && parts[0] == "v1" && parts[1] == "file":
		switch r.Method {
		case http.MethodGet:
			s.getFile(w, parts[2], strings.Join(parts[3:], "/"))
		case http.MethodPut:
			s.putFile(w, r, parts[2], strings.Join(parts[3:], "/"))
		case http.MethodDelete:
			s.deleteFile(w, r, parts[2], strings.Join(parts[3:], "/"))
		default:
			http.Error(w, "unknown endpoint\n", http.StatusNotFound)
		}
	default:
		http.Error(w, "unknown endpoint\n", http.StatusNotFound)
	}
}

func (s *server) manifest(w http.ResponseWriter, root string) {
	base, ok := s.roots[root]
	if !ok {
		http.Error(w, "unknown root\n", http.StatusNotFound)
		return
	}
	if st, err := os.Stat(base); err != nil || !st.IsDir() {
		http.Error(w, "unknown root\n", http.StatusNotFound)
		return
	}
	var lines []string
	filepath.Walk(base, func(path string, info os.FileInfo, err error) error {
		if err != nil || info == nil {
			return nil
		}
		name := info.Name()
		if info.IsDir() {
			if path != base && ignored(name) {
				return filepath.SkipDir
			}
			return nil
		}
		if ignored(name) || strings.ContainsAny(name, "\t\n") {
			return nil
		}
		rel, err := filepath.Rel(base, path)
		if err != nil {
			return nil
		}
		sha, err := s.cachedSHA(path)
		if err != nil {
			return nil
		}
		lines = append(lines, fmt.Sprintf("%s\t%d\t%d\t%s\n", sha, info.Size(), info.ModTime().Unix(), filepath.ToSlash(rel)))
		return nil
	})
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	for _, l := range lines {
		io.WriteString(w, l)
	}
}

func (s *server) getFile(w http.ResponseWriter, root, rel string) {
	full, ok := s.resolve(root, rel)
	if !ok {
		http.Error(w, "no such file\n", http.StatusNotFound)
		return
	}
	f, err := os.Open(full)
	if err != nil {
		http.Error(w, "no such file\n", http.StatusNotFound)
		return
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil || !st.Mode().IsRegular() {
		http.Error(w, "no such file\n", http.StatusNotFound)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("Content-Length", fmt.Sprintf("%d", st.Size()))
	io.Copy(w, f)
}

func (s *server) putFile(w http.ResponseWriter, r *http.Request, root, rel string) {
	full, ok := s.resolve(root, rel)
	if !ok {
		http.Error(w, "bad path\n", http.StatusBadRequest)
		return
	}
	if r.ContentLength < 0 || r.ContentLength > maxBody {
		http.Error(w, "need Content-Length\n", http.StatusLengthRequired)
		return
	}
	baseSHA := r.Header.Get("X-Hozon-Base")
	wantSHA := r.Header.Get("X-Hozon-Sha256")

	if err := os.MkdirAll(s.tmp, 0o755); err != nil {
		http.Error(w, "server error\n", http.StatusInternalServerError)
		return
	}
	tmp := filepath.Join(s.tmp, fmt.Sprintf("%d-%d.part", os.Getpid(), time.Now().UnixNano()))
	f, err := os.Create(tmp)
	if err != nil {
		http.Error(w, "server error\n", http.StatusInternalServerError)
		return
	}
	h := sha256.New()
	written, err := io.Copy(io.MultiWriter(f, h), io.LimitReader(r.Body, r.ContentLength))
	if err == nil && written != r.ContentLength {
		err = io.ErrUnexpectedEOF
	}
	if err == nil {
		err = f.Sync()
	}
	f.Close()
	if err != nil {
		os.Remove(tmp)
		http.Error(w, "short body\n", http.StatusBadRequest)
		return
	}
	got := hex.EncodeToString(h.Sum(nil))
	if wantSHA != "" && wantSHA != got {
		os.Remove(tmp)
		http.Error(w, "body hash mismatch\n", http.StatusUnprocessableEntity)
		return
	}

	s.writeMu.Lock()
	cur := currentSHA(full)
	if cur != baseSHA {
		s.writeMu.Unlock()
		os.Remove(tmp)
		w.Header().Set("Content-Length", fmt.Sprintf("%d", len(cur)+1))
		w.WriteHeader(http.StatusConflict)
		io.WriteString(w, cur+"\n")
		return
	}
	if cur != "none" {
		s.backup(root, rel, full)
	}
	if err := os.MkdirAll(filepath.Dir(full), 0o755); err != nil {
		s.writeMu.Unlock()
		os.Remove(tmp)
		http.Error(w, "server error\n", http.StatusInternalServerError)
		return
	}
	if mt := r.Header.Get("X-Hozon-Mtime"); mt != "" {
		var sec int64
		if _, err := fmt.Sscanf(mt, "%d", &sec); err == nil && sec > 0 {
			t := time.Unix(sec, 0)
			os.Chtimes(tmp, t, t)
		}
	}
	if err := os.Rename(tmp, full); err != nil {
		s.writeMu.Unlock()
		os.Remove(tmp)
		http.Error(w, "server error\n", http.StatusInternalServerError)
		return
	}
	s.writeMu.Unlock()
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	fmt.Fprintf(w, "%s\n", got)
}

func (s *server) deleteFile(w http.ResponseWriter, r *http.Request, root, rel string) {
	full, ok := s.resolve(root, rel)
	if !ok {
		http.Error(w, "bad path\n", http.StatusBadRequest)
		return
	}
	baseSHA := r.Header.Get("X-Hozon-Base")

	s.writeMu.Lock()
	defer s.writeMu.Unlock()
	cur := currentSHA(full)
	if cur == "none" {
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		fmt.Fprint(w, "none\n")
		return
	}
	if cur != baseSHA {
		w.Header().Set("Content-Length", fmt.Sprintf("%d", len(cur)+1))
		w.WriteHeader(http.StatusConflict)
		io.WriteString(w, cur+"\n")
		return
	}
	s.backup(root, rel, full)
	if err := os.Remove(full); err != nil {
		http.Error(w, "server error\n", http.StatusInternalServerError)
		return
	}
	// tidy empty sub-directories, but never the root itself
	base := s.roots[root]
	d := filepath.Dir(full)
	for d != base && strings.HasPrefix(d, base+string(os.PathSeparator)) {
		if err := os.Remove(d); err != nil {
			break
		}
		d = filepath.Dir(d)
	}
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	fmt.Fprint(w, "deleted\n")
}

// ---------------------------------------------------------------- setup

type candidate struct {
	label string
	path  string
	kind  string // native | folder
}

func hexish(s string) bool {
	if len(s) != 16 {
		return false
	}
	_, err := hex.DecodeString(s)
	return err == nil
}

func hex32(s string) bool {
	if len(s) != 32 {
		return false
	}
	_, err := hex.DecodeString(s)
	return err == nil
}

// nativeSaveDirs lists the save containers of Eden-style nands: the folder that
// holds one directory per title id is the one Hozon syncs as "native".
//
// The layout is  save/<uid 16 hex>/<save id 32 hex>/<title id 16 hex>/...  so a
// directory qualifies when it contains 16-hex children and is itself (or sits
// under) a 32-hex save id. This keeps the <uid> level from being picked.
func nativeSaveDirs(nand string) []string {
	var out []string
	seen := map[string]bool{}
	for _, p := range []string{
		filepath.Join(nand, "user", "save"), // new layout: save/<uid>/<save id>
		filepath.Join(nand, "save"),
	} {
		filepath.Walk(p, func(path string, info os.FileInfo, err error) error {
			if err != nil || info == nil || !info.IsDir() {
				return nil
			}
			ents, err := os.ReadDir(path)
			if err != nil {
				return nil
			}
			hasTitle := false
			for _, e := range ents {
				if e.IsDir() && hexish(e.Name()) {
					hasTitle = true
					break
				}
			}
			if !hasTitle {
				return nil
			}
			base := filepath.Base(path)
			if hex32(base) || hex32(filepath.Base(filepath.Dir(path))) {
				if !seen[path] {
					seen[path] = true
					out = append(out, path)
				}
				return filepath.SkipDir
			}
			return nil
		})
	}
	return out
}

func retroarchDir(name string) string {
	home, _ := os.UserHomeDir()
	cands := []string{
		filepath.Join(home, ".var/app/org.libretro.RetroArch/config/retroarch", name),
		filepath.Join(home, ".config/retroarch", name),
		filepath.Join(home, "retroarch", name),
	}
	for _, c := range cands {
		if st, err := os.Stat(c); err == nil && st.IsDir() {
			return c
		}
	}
	return ""
}

func lanIP() string {
	ifs, _ := net.Interfaces()
	for _, ifc := range ifs {
		if ifc.Flags&net.FlagUp == 0 || ifc.Flags&net.FlagLoopback != 0 {
			continue
		}
		addrs, _ := ifc.Addrs()
		for _, a := range addrs {
			if ipnet, ok := a.(*net.IPNet); ok && ipnet.IP.To4() != nil {
				return ipnet.IP.String()
			}
		}
	}
	return "127.0.0.1"
}

func runSetup(port int) (roots, string, int) {
	in := bufio.NewReader(os.Stdin)
	ask := func(q string) bool {
		fmt.Printf("%s [Y/n] ", q)
		line, _ := in.ReadString('\n')
		line = strings.TrimSpace(line)
		return line == "" || strings.EqualFold(line, "y") || strings.EqualFold(line, "yes")
	}

	home, _ := os.UserHomeDir()
	chosen := roots{}
	var natives []candidate
	seen := map[string]bool{}
	addNative := func(p string) {
		if p == "" || seen[p] {
			return
		}
		seen[p] = true
		natives = append(natives, candidate{label: "console saves (Eden/Lichii nand)", path: p, kind: "native"})
	}
	for _, nand := range []string{
		filepath.Join(home, ".local/share/eden/nand"),
		filepath.Join(home, "Applications/Lichii/user/nand"),
	} {
		for _, d := range nativeSaveDirs(nand) {
			addNative(d)
		}
	}

	fmt.Println("hozon: found these save folders (nothing is changed until you say yes)")
	var folders []candidate
	for _, c := range natives {
		folders = append(folders, c)
	}
	if d := retroarchDir("saves"); d != "" {
		folders = append(folders, candidate{"RetroArch saves", d, "folder"})
	}
	if d := retroarchDir("states"); d != "" {
		folders = append(folders, candidate{"RetroArch states", d, "folder"})
	}
	if len(folders) == 0 {
		fmt.Println("  (none found — pass --root name=path yourself)")
	}
	for i, c := range folders {
		fmt.Printf("  %d) %-28s %s\n", i+1, c.label, c.path)
	}
	picked := 0
	for i, c := range folders {
		if ask(fmt.Sprintf("  use %d)?", i+1)) {
			_ = i
			if c.kind == "native" {
				chosen["native"] = c.path
			} else if strings.Contains(c.label, "states") {
				chosen["retroarch-states"] = c.path
			} else {
				chosen["retroarch-saves"] = c.path
			}
			picked++
		}
	}
	if picked == 0 {
		fmt.Println("hozon: nothing selected; pass --root name=path to serve folders")
	}

	if port == 0 {
		port = envInt("HOZON_PORT", defaultPort)
	}
	dir, _ := os.Getwd()
	ini := filepath.Join(dir, "hozon.ini")
	tok := randHex(16)
	ip := lanIP()
	var b strings.Builder
	fmt.Fprintf(&b, "# Hozon config - copy this file to sdmc:/switch/hozon/hozon.ini\n")
	fmt.Fprintf(&b, "server = http://%s:%d\n", ip, port)
	fmt.Fprintf(&b, "token  = %s\n\n", tok)
	if p, ok := chosen["native"]; ok {
		fmt.Fprintf(&b, "[native]\nremote = native\n\n")
		_ = p
	}
	if _, ok := chosen["retroarch-saves"]; ok {
		fmt.Fprintf(&b, "[folder retroarch-saves]\nlocal  = sdmc:/retroarch/saves\nremote = retroarch-saves\n\n")
	}
	if _, ok := chosen["retroarch-states"]; ok {
		fmt.Fprintf(&b, "[folder retroarch-states]\nlocal  = sdmc:/retroarch/states\nremote = retroarch-states\n\n")
	}
	if err := os.WriteFile(ini, []byte(b.String()), 0o600); err != nil {
		log.Printf("could not write %s: %v", ini, err)
	} else {
		fmt.Printf("\nwrote %s\n", ini)
	}
	fmt.Printf("\nnext:\n  1. copy hozon.ini to the SD card at  /switch/hozon/hozon.ini\n")
	fmt.Printf("  2. on the console: hbmenu -> hozon -> A\n")
	fmt.Printf("\nserving on http://%s:%d  (token in hozon.ini)\n\n", ip, port)
	return chosen, tok, port
}

func randHex(n int) string {
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		return "change-me"
	}
	return hex.EncodeToString(b)
}

// ---------------------------------------------------------------- main

func main() {
	flag.Var(&flagRoots, "root", "name=path (repeatable, or HOZON_ROOTS=\"a=/x,b=/y\")")
	flag.Parse()
	if *flagVer {
		fmt.Println("hozon-server 1")
		return
	}

	if *flagToken == "" {
		*flagToken = os.Getenv("HOZON_TOKEN")
	}
	if *flagPort == 0 {
		*flagPort = envInt("HOZON_PORT", 0)
	}
	if *flagListen == "" {
		*flagListen = env("HOZON_LISTEN", "")
	}
	if *flagHist == "" {
		*flagHist = env("HOZON_HISTORY", "hozon-history")
	}
	if *flagTmp == "" {
		*flagTmp = env("HOZON_TMP", ".hozon-tmp")
	}
	if *flagDays == 0 {
		*flagDays = envInt("HOZON_HISTORY_DAYS", 30)
	}
	if len(flagRoots) == 0 {
		if v := os.Getenv("HOZON_ROOTS"); v != "" {
			flagRoots.Set(v)
		}
	}

	if *flagSetup && len(flagRoots) == 0 {
		r, tok, port := runSetup(*flagPort)
		flagRoots = r
		*flagToken = tok
		*flagPort = port
	}
	if len(flagRoots) == 0 {
		fmt.Fprintln(os.Stderr, "no roots. Run with --setup, or --root name=path (HOZON_ROOTS=\"a=/x,b=/y\")")
		fmt.Fprintln(os.Stderr, "usage: hozon-server --setup | --root native=/path/to/saves --token TOKEN [--port 30028]")
		os.Exit(2)
	}
	if *flagToken == "" {
		fmt.Fprintln(os.Stderr, "hozon-server: set a token with --token or HOZON_TOKEN")
		os.Exit(2)
	}
	if *flagPort == 0 {
		*flagPort = defaultPort
	}

	s := &server{
		roots:       flagRoots,
		token:       *flagToken,
		history:     *flagHist,
		tmp:         *flagTmp,
		historyDays: *flagDays,
		cache:       map[string]cachedHash{},
	}
	for name, path := range s.roots {
		state := ""
		if st, err := os.Stat(path); err != nil || !st.IsDir() {
			state = "  (MISSING)"
		}
		fmt.Printf("root %-18s %s%s\n", name, path, state)
	}

	addr := fmt.Sprintf("%s:%d", *flagListen, *flagPort)
	fmt.Printf("hozon listening on %s\n", addr)
	srv := &http.Server{Addr: addr, Handler: s, ReadHeaderTimeout: 10 * time.Second}
	if err := srv.ListenAndServe(); err != nil {
		log.Fatal(err)
	}
}
