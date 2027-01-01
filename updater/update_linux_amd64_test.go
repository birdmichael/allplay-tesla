package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"crypto/ed25519"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	syncatomic "sync/atomic"
	"testing"
	"time"
)

func must(t *testing.T, e error) {
	t.Helper()
	if e != nil {
		t.Fatal(e)
	}
}
func put(t *testing.T, p, s string, mode os.FileMode) {
	t.Helper()
	must(t, os.MkdirAll(filepath.Dir(p), 0755))
	must(t, os.WriteFile(p, []byte(s), mode))
}
func setup(t *testing.T) {
	root := t.TempDir()
	live = root + "/live"
	store = root + "/store"
	must(t, os.Mkdir(store, 0700))
	for name, mode := range files {
		put(t, live+"/"+name, "old", mode)
	}
}
func TestLocate(t *testing.T) {
	setup(t)
	base := filepath.Dir(live)
	run := base + "/runtime"
	must(t, os.Mkdir(run, 0755))
	if d, e := locate(base+"/absent", run); e != nil || d != run {
		t.Fatal(d, e)
	}
	if _, e := locate(base, run); e == nil {
		t.Fatal("unrecognized home")
	}
	put(t, base+"/autostart.sh", "SOURCE=/home/allplay-tesla/live", 0700)
	if _, e := locate(base, run); e == nil {
		t.Fatal("different versions")
	}
	for name, mode := range files {
		put(t, run+"/"+name, "old", mode)
	}
	if d, e := locate(base, run); e != nil || d != live {
		t.Fatal(d, e)
	}
	put(t, run+"/bin/carplay-view", "other", 0755)
	if _, e := locate(base, run); e == nil {
		t.Fatal("conflict")
	}
}
func bundle(t *testing.T, extra string) (Manifest, []byte) {
	var b bytes.Buffer
	z := gzip.NewWriter(&b)
	w := tar.NewWriter(z)
	add := func(name string, mode int64) {
		must(t, w.WriteHeader(&tar.Header{Name: "allplay-tesla/" + name, Mode: mode, Size: 3}))
		_, e := w.Write([]byte("new"))
		must(t, e)
	}
	for name, mode := range files {
		add(name, int64(mode))
	}
	if extra != "" {
		add(extra, 0755)
	}
	must(t, w.Close())
	must(t, z.Close())
	return Manifest{Commit: strings.Repeat("b", 40), Size: int64(b.Len()), SHA: hash(b.Bytes())}, b.Bytes()
}
func TestArchive(t *testing.T) {
	setup(t)
	for _, extra := range []string{"../outside", "bin/carplay-view", "identity/key"} {
		m, b := bundle(t, extra)
		if stage(m, b) == nil {
			t.Fatal(extra)
		}
	}
	m, b := bundle(t, "")
	b[0] ^= 1
	if stage(m, b) == nil {
		t.Fatal("digest")
	}
}
func TestSwap(t *testing.T) {
	for _, health := range []bool{true, false} {
		setup(t)
		m, b := bundle(t, "")
		must(t, stage(m, b))
		for _, n := range []string{"phone-state", "wired-pair", "identity"} {
			put(t, live+"/"+n+"/data", "personal", 0600)
		}
		if activate(8, false, func(string) bool { return false }) == nil {
			t.Fatal("parking gate")
		}
		yes := func(string) bool { return true }
		must(t, activate(8, false, yes))
		j, e := transaction()
		must(t, e)
		if read(live+"/bin/carplay-view") != "new" {
			t.Fatal("switch")
		}
		if activate(9, false, yes) == nil {
			t.Fatal("pending ignored")
		}
		must(t, finish(j, health))
		if health {
			put(t, live+"/phone-state/data", "changed", 0600)
			must(t, activate(8, true, yes))
			j, e = transaction()
			must(t, e)
			must(t, finish(j, true))
			if read(live+"/phone-state/data") != "changed" {
				t.Fatal("pair lost")
			}
		}
		if read(live+"/bin/carplay-view") != "old" || read(live+"/identity/data") != "personal" || read(live+"/wired-pair/data") != "personal" {
			t.Fatal("rollback")
		}
	}
}
func TestSigned(t *testing.T) {
	pub, priv, e := ed25519.GenerateKey(nil)
	must(t, e)
	publicKey = hex.EncodeToString(pub)
	m, _ := bundle(t, "")
	m.Channel = "stable"
	m.Platform = "atom"
	m.Firmware = firmware
	m.Variant = "full"
	m.Build = 8
	m.Minimum = 1
	m.Version = "0.1.0"
	m.Asset = "bm-carplay-atom-" + firmware + "-full-" + m.Commit + ".tar.gz"
	b, e := json.Marshal(m)
	must(t, e)
	sig := ed25519.Sign(priv, b)
	_, e = verify(b, sig, "stable")
	must(t, e)
	if _, e = verify(b, sig, "preview"); e == nil {
		t.Fatal("channel")
	}
	other := m
	other.Firmware = "2026.26.200.11"
	if firmware == other.Firmware {
		other.Firmware = "2026.2.11"
	}
	wrong, _ := json.Marshal(other)
	if _, e = verify(wrong, ed25519.Sign(priv, wrong), "stable"); e == nil {
		t.Fatal("foreign firmware")
	}
	sig[0] ^= 1
	if _, e = verify(b, sig, "stable"); e == nil {
		t.Fatal("tampered")
	}
	a := app{current: 7, m: m, State: State{Check: true}}
	if !a.available() || a.auto(time.Now()) != 'c' {
		t.Fatal("new version")
	}
	a.Highest = 9
	if a.available() {
		t.Fatal("replay")
	}
}
func TestPublished(t *testing.T) {
	if os.Getenv("CHECK_PACKAGE") == "" {
		t.Skip("optional local CI package")
	}
	publicKey = read("/dist/public")
	sig, e := os.ReadFile("/dist/" + manifestName() + ".sig")
	must(t, e)
	b, e := os.ReadFile("/dist/" + manifestName())
	must(t, e)
	m, e := verify(b, sig, "stable")
	must(t, e)
	archive, e := os.ReadFile("/dist/" + m.Asset)
	must(t, e)
	must(t, extract(m, archive, t.TempDir()))
}

func TestRecovery(t *testing.T) {
	setup(t)
	m, b := bundle(t, "")
	must(t, stage(m, b))
	old, e := inventory(live)
	must(t, e)
	newer, e := inventory(store + "/candidate")
	must(t, e)
	// Power lost after durable journal write, before the directory switch.
	j := Transaction{Old: old, New: newer, Build: 8}
	must(t, writeJSON("pending", j))
	must(t, finish(j, false))
	if read(live+"/bin/carplay-view") != "old" {
		t.Fatal("changed live")
	}
	must(t, activate(8, false, func(string) bool { return true }))
	j, e = transaction()
	must(t, e)
	// Power lost after promoting the backup but before clearing pending.
	must(t, os.Rename(store+"/candidate", store+"/previous"))
	must(t, finish(j, true))
	put(t, store+"/previous/bin/carplay-view", "altered", 0755)
	if activate(8, true, func(string) bool { return true }) == nil {
		t.Fatal("restored corrupted backup")
	}
	if read(live+"/bin/carplay-view") != "new" {
		t.Fatal("damaged live")
	}
}

func TestPolicy(t *testing.T) {
	now := time.Now()
	receiver.record(5, true)
	if receiver.idle() {
		t.Fatal("premature")
	}
	receiver.since = now.Add(-11 * time.Second)
	a := app{current: 8, m: Manifest{Build: 9}, State: State{Download: true}}
	if a.auto(now) != 'd' {
		t.Fatal("automatic download")
	}
	a.ready = true
	if a.auto(now) != 0 {
		t.Fatal("installed without opt in")
	}
	a.Install = true
	if a.auto(now) != 'i' {
		t.Fatal("automatic install")
	}
	receiver.record(5, false)
	if a.auto(now) != 0 {
		t.Fatal("active session")
	}
	receiver.record(6, true)
	if receiver.idle() {
		t.Fatal("new worker")
	}
}

func TestParked(t *testing.T) {
	cases := []struct {
		name      string
		speed     string
		gear      string
		parkBrake string
		want      bool
	}{
		{"strict-p-zero", `"0"`, `"P"`, "", true},
		{"strict-p-zero-decimal", `"0.00"`, `"P"`, `"false"`, true},
		{"atom-invalid-with-park-brake-quoted", "<invalid>", "<invalid>", `"true"`, true},
		{"atom-invalid-quoted-with-park-brake", `"<invalid>"`, `"<invalid>"`, `"true"`, true},
		{"read-failure-with-park-brake", "", "", "true", false},
		{"speed-read-failure", "", `"P"`, `"true"`, false},
		{"gear-read-failure", `"0"`, "", `"true"`, false},
		{"fractional-speed-invalid-gear", `"0.5"`, "<invalid>", `"true"`, false},
		{"malformed-speed-invalid-gear", `"0oops"`, "<invalid>", `"true"`, false},
		{"zero-speed-invalid-gear-with-brake", `"0"`, "<invalid>", `"true"`, true},
		{"invalid-speed-p-gear-with-brake", "<invalid>", `"P"`, `"true"`, true},
		{"invalid-without-park-brake", "<invalid>", "<invalid>", `"false"`, false},
		{"all-invalid", "<invalid>", "<invalid>", "<invalid>", false},
		{"drive-hold-rejected", `"0"`, `"D"`, `"true"`, false},
		{"reverse-rejected", `"0"`, `"R"`, `"true"`, false},
		{"neutral-rejected", `"0"`, `"N"`, `"true"`, false},
		{"sna-gear-rejected", `"0"`, `"SNA"`, `"true"`, false},
		{"nonzero-speed-in-p-rejected", `"1.5"`, `"P"`, `"true"`, false},
		{"nonzero-speed-invalid-gear-rejected", `"5"`, "<invalid>", `"true"`, false},
	}
	for _, tc := range cases {
		if got := isParked(tc.speed, tc.gear, tc.parkBrake); got != tc.want {
			t.Errorf("%s: isParked(%q, %q, %q) = %v, want %v", tc.name, tc.speed, tc.gear, tc.parkBrake, got, tc.want)
		}
	}
}

func TestCommandQueueAndBusyStatus(t *testing.T) {
	busyCalls := 0
	q := newCommandQueue(func() { busyCalls++ })
	if !q.enqueue('c') {
		t.Fatal("idle enqueue should succeed")
	}
	if got := <-q.ch; got != 'c' {
		t.Fatalf("got %q, want 'c'", got)
	}
	q.setBusy(true)
	// Heavy commands during busy should not be silently dropped; they invoke onBusy.
	if q.enqueue('d') {
		t.Fatal("heavy command while busy should be rejected")
	}
	if busyCalls != 1 {
		t.Fatalf("busyCalls = %d, want 1", busyCalls)
	}
	// Setting toggles while busy are buffered until capacity, then invoke onBusy.
	for i := 0; i < 4; i++ {
		if !q.enqueue('a') {
			t.Fatalf("setting enqueue %d failed", i)
		}
	}
	if q.enqueue('t') {
		t.Fatal("overflow setting enqueue should trigger onBusy")
	}
	if busyCalls != 2 {
		t.Fatalf("busyCalls = %d, want 2", busyCalls)
	}
	for i := 0; i < 4; i++ {
		if got := <-q.ch; got != 'a' {
			t.Fatalf("buffered cmd %d = %q, want 'a'", i, got)
		}
	}
	// Verify busy bit (256) and non-destructive busy notice formatting.
	a := app{current: 5, State: State{Check: true}}
	a.setBusy(true)
	line := a.formatStatus("正在执行上一项操作，请稍候").encode(0)
	if !strings.HasPrefix(line, "385 ") || !strings.Contains(line, "正在执行上一项操作，请稍候") {
		t.Fatalf("unexpected busy status line: %q", line)
	}
	a.setBusy(false)
	idleLine := a.formatStatus("更新服务就绪").encode(0)
	if !strings.HasPrefix(idleLine, "129 ") {
		t.Fatalf("unexpected idle status line: %q", idleLine)
	}
}

func TestParseMirrors(t *testing.T) {
	def := parseMirrors("")
	if len(def) < 2 || def[len(def)-1] != "" {
		t.Fatalf("expected default mirrors with direct fallback, got %v", def)
	}
	custom := parseMirrors("https://m1.example.com, http://insecure.example.com, https://m2.example.com/")
	want := []string{"https://m1.example.com/", "https://m2.example.com/", ""}
	if len(custom) != len(want) {
		t.Fatalf("got %v, want %v", custom, want)
	}
	for i := range want {
		if custom[i] != want[i] {
			t.Fatalf("got[%d]=%q, want %q", i, custom[i], want[i])
		}
	}
	directOnly := parseMirrors("direct")
	if len(directOnly) != 1 || directOnly[0] != "" {
		t.Fatalf("expected direct-only, got %v", directOnly)
	}
}

func TestMirrorFallbackAndVerification(t *testing.T) {
	pub, priv, e := ed25519.GenerateKey(nil)
	must(t, e)
	oldKey := publicKey
	oldReleases := releases
	oldTransport := baseTransport
	oldDial := sourceDialTimeout
	oldHeader := sourceHeaderTimeout
	oldManifestTimeout := manifestSourceTimeout
	oldPackageTimeout := packageSourceTimeout
	t.Cleanup(func() {
		publicKey = oldKey
		releases = oldReleases
		baseTransport = oldTransport
		sourceDialTimeout = oldDial
		sourceHeaderTimeout = oldHeader
		manifestSourceTimeout = oldManifestTimeout
		packageSourceTimeout = oldPackageTimeout
	})
	publicKey = hex.EncodeToString(pub)

	m, pkgBytes := bundle(t, "")
	m.Channel = "preview"
	m.Platform = "atom"
	m.Firmware = firmware
	m.Variant = "full"
	m.Build = 42
	m.Minimum = 1
	m.Version = "0.1.0"
	m.Asset = "bm-carplay-atom-" + firmware + "-full-" + m.Commit + ".tar.gz"
	manifestBytes, e := json.Marshal(m)
	must(t, e)
	manifestSig := ed25519.Sign(priv, manifestBytes)

	tamperedBytes := append([]byte(nil), manifestBytes...)
	tamperedBytes[0] ^= 0x20 // invalid JSON/signature mismatch
	tamperedPkg := append([]byte(nil), pkgBytes...)
	tamperedPkg[0] ^= 0xFF

	manifestPath := "/https://github.com/birdmichael/allplay-tesla/releases/latest/download/" + manifestName()
	sigPath := manifestPath + ".sig"
	pkgPath := "/https://github.com/birdmichael/allplay-tesla/releases/download/atom-42-" + m.Commit[:10] + "/" + m.Asset

	// Share one TLS client transport that trusts our local test server.
	// Use path-based mirror prefixes so primary and backup share the cert.
	var mode syncatomic.Int32 // 0=ok, 1=http500, 2=timeout, 3=tampered
	var primaryHits, backupHits syncatomic.Int32
	router := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if strings.HasPrefix(r.URL.Path, "/primary/") {
			primaryHits.Add(1)
			rel := strings.TrimPrefix(r.URL.Path, "/primary")
			switch mode.Load() {
			case 1:
				http.Error(w, "upstream down", http.StatusBadGateway)
				return
			case 2:
				time.Sleep(400 * time.Millisecond)
				http.Error(w, "too slow", http.StatusGatewayTimeout)
				return
			case 3:
				switch rel {
				case manifestPath:
					_, _ = w.Write(tamperedBytes)
				case sigPath:
					_, _ = w.Write(manifestSig)
				case pkgPath:
					_, _ = w.Write(tamperedPkg)
				default:
					http.NotFound(w, r)
				}
				return
			}
			switch rel {
			case manifestPath:
				_, _ = w.Write(manifestBytes)
			case sigPath:
				_, _ = w.Write(manifestSig)
			case pkgPath:
				_, _ = w.Write(pkgBytes)
			default:
				http.NotFound(w, r)
			}
			return
		}
		if strings.HasPrefix(r.URL.Path, "/backup/") {
			backupHits.Add(1)
			rel := strings.TrimPrefix(r.URL.Path, "/backup")
			switch rel {
			case manifestPath:
				_, _ = w.Write(manifestBytes)
			case sigPath:
				_, _ = w.Write(manifestSig)
			case pkgPath:
				_, _ = w.Write(pkgBytes)
			default:
				http.NotFound(w, r)
			}
			return
		}
		http.NotFound(w, r)
	}))
	defer router.Close()

	baseTransport = router.Client().Transport.(*http.Transport).Clone()
	sourceDialTimeout = 200 * time.Millisecond
	sourceHeaderTimeout = 150 * time.Millisecond
	manifestSourceTimeout = 200 * time.Millisecond
	packageSourceTimeout = 200 * time.Millisecond

	t.Setenv("ALLPLAY_UPDATE_MIRRORS", router.URL+"/primary/,"+router.URL+"/backup/,direct")

	// 1) Primary mirror succeeds without touching backup.
	mode.Store(0)
	primaryHits.Store(0)
	backupHits.Store(0)
	gotM, _, _, err := fetchVerifiedLatest("preview")
	must(t, err)
	if gotM != m || primaryHits.Load() < 2 || backupHits.Load() != 0 {
		t.Fatalf("primary success mismatch: primary=%d backup=%d", primaryHits.Load(), backupHits.Load())
	}
	gotPkg, err := downloadVerified(gotM)
	must(t, err)
	if !bytes.Equal(gotPkg, pkgBytes) || backupHits.Load() != 0 {
		t.Fatalf("primary package download mismatch: backup=%d", backupHits.Load())
	}

	// 2) Primary mirror fails with 502 -> falls back to backup mirror.
	mode.Store(1)
	primaryHits.Store(0)
	backupHits.Store(0)
	gotM, _, _, err = fetchVerifiedLatest("preview")
	must(t, err)
	if gotM != m || primaryHits.Load() == 0 || backupHits.Load() == 0 {
		t.Fatalf("502 fallback failed: primary=%d backup=%d", primaryHits.Load(), backupHits.Load())
	}
	gotPkg, err = downloadVerified(gotM)
	must(t, err)
	if !bytes.Equal(gotPkg, pkgBytes) {
		t.Fatal("502 package fallback mismatch")
	}

	// 3) Primary mirror times out -> falls back to backup mirror.
	mode.Store(2)
	primaryHits.Store(0)
	backupHits.Store(0)
	gotM, _, _, err = fetchVerifiedLatest("preview")
	must(t, err)
	if gotM != m || primaryHits.Load() == 0 || backupHits.Load() == 0 {
		t.Fatalf("timeout fallback failed: primary=%d backup=%d", primaryHits.Load(), backupHits.Load())
	}

	// 4) Primary mirror returns tampered manifest/package -> rejected by Ed25519 / SHA-256 and falls back to backup.
	mode.Store(3)
	primaryHits.Store(0)
	backupHits.Store(0)
	gotM, _, _, err = fetchVerifiedLatest("preview")
	must(t, err)
	if gotM != m || primaryHits.Load() < 2 || backupHits.Load() < 2 {
		t.Fatalf("tampered manifest fallback failed: primary=%d backup=%d", primaryHits.Load(), backupHits.Load())
	}
	gotPkg, err = downloadVerified(gotM)
	must(t, err)
	if !bytes.Equal(gotPkg, pkgBytes) {
		t.Fatal("tampered package fallback mismatch")
	}

	// 5) When every source returns tampered data, verification must fail and never accept it.
	t.Setenv("ALLPLAY_UPDATE_MIRRORS", router.URL+"/primary/")
	// Make direct fallback point to an invalid unreachable local port by overriding releases
	releases = router.URL + "/primary/missing/"
	if _, _, _, err = fetchVerifiedLatest("preview"); err == nil {
		t.Fatal("expected error when all sources fail or tamper")
	}
}

func TestConcurrentBusyRejection(t *testing.T) {
	var last string
	a := app{current: 100}
	a.publisher.write = func(line string) { last = line }
	q := newCommandQueue(a.publisher.reject)
	q.setBusy(true)
	a.setBusy(true)
	a.show("开始")
	if q.enqueue('c') || !strings.Contains(last, "请求未受理") {
		t.Fatal(last)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 0; i < 100; i++ {
			q.enqueue('c')
		}
	}()
	for i := 0; i < 100; i++ {
		a.Check = !a.Check
		a.m.Build = i
		a.show("执行中")
	}
	<-done
	a.setBusy(false)
	a.show("完成")
	// 101 rejections survive immediate completion, busy bit clears.
	if !strings.HasPrefix(last, "51840 99 ") || !strings.Contains(last, "完成") {
		t.Fatal(last)
	}
}
