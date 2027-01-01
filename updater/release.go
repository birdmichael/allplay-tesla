package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

const releases = "https://github.com/birdmichael/allplay-tesla/releases/"

// The build job pins the target before the package allowlist is constructed.
var firmware = "2026.2.11"
var profile = "compatibility/" + firmware + "/"

func manifestName() string {
	if firmware == "2026.26.200.11" {
		return "update-2026.26.200.11.json"
	}
	return "update.json"
}

const limit = 16 << 20

var publicKey, build string // linked by the release job
var bad = errors.New("版本、签名或文件校验失败")

type Manifest struct {
	Version  string `json:"version"`
	Build    int    `json:"build"`
	Channel  string `json:"channel"`
	Platform string `json:"platform"`
	Firmware string `json:"firmware"`
	Variant  string `json:"variant"`
	Commit   string `json:"commit"`
	Asset    string `json:"asset"`
	SHA      string `json:"sha256"`
	Size     int64  `json:"size"`
	Minimum  int    `json:"minUpdaterVersion"`
	Notes    string `json:"changelog"`
}

func hash(b []byte) string { return fmt.Sprintf("%x", sha256.Sum256(b)) }
func verify(data, sig []byte, channel string) (m Manifest, err error) {
	key, e := hex.DecodeString(publicKey)
	if e != nil || len(key) != 32 || !ed25519.Verify(key, data, sig) || json.Unmarshal(data, &m) != nil ||
		m.Channel != channel || m.Build < 1 || m.Minimum != 1 || m.Platform != "atom" || m.Firmware != firmware || m.Variant != "full" ||
		!regexp.MustCompile(`^[0-9a-f]{40}$`).MatchString(m.Commit) || !regexp.MustCompile(`^[0-9a-f]{64}$`).MatchString(m.SHA) ||
		!regexp.MustCompile(`^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$`).MatchString(m.Version) ||
		m.Asset != "bm-carplay-atom-"+firmware+"-full-"+m.Commit+".tar.gz" || m.Size <= 0 || m.Size > limit {
		return Manifest{}, bad
	}
	return m, nil
}

var client = &http.Client{Timeout: 90 * time.Second, CheckRedirect: func(r *http.Request, via []*http.Request) error {
	h := r.URL.Hostname()
	if len(via) > 6 || r.URL.Scheme != "https" || !(h == "github.com" || strings.HasSuffix(h, ".githubusercontent.com")) {
		return bad
	}
	return nil
}}

func get(url string, n int64) ([]byte, error) {
	r, e := client.Get(url)
	if e != nil {
		return nil, e
	}
	defer r.Body.Close()
	if r.StatusCode != 200 || r.ContentLength > n {
		return nil, fmt.Errorf("HTTP %d", r.StatusCode)
	}
	b, e := io.ReadAll(io.LimitReader(r.Body, n+1))
	if e != nil || int64(len(b)) > n {
		return nil, bad
	}
	return b, nil
}
func latest(channel string) ([]byte, []byte, error) {
	url := releases + "latest/download/" + manifestName()
	if channel == "stable" {
		url = releases + "download/allplay-stable/" + manifestName()
	}
	b, e := get(url, 32768)
	if e != nil {
		return nil, nil, e
	}
	s, e := get(url+".sig", 64)
	return b, s, e
}
func download(m Manifest) ([]byte, error) {
	url := fmt.Sprintf("%sdownload/atom-%d-%s/%s", releases, m.Build, m.Commit[:10], m.Asset)
	return get(url, m.Size)
}

var files = map[string]os.FileMode{
	"bin/allplay-rootd": 0755, "bin/allplay-usb": 0755, "bin/allplay-btbridge": 0755, "bin/carplay-allplay": 0755,
	"bin/carplay-supervisor": 0755, "bin/carplay-view": 0755, "bin/allplay-updater": 0755,
	"apps/AllPlayView/libAllPlayView.so": 0755, "apps/AllPlayView/app.conf": 0644, "apps/AllPlayView/allplay.png": 0644,
	"restart_media.sh": 0755, "bsa-dg-overlay.sh": 0755, "inject/ptrace_call": 0755, "inject/allplay_sched4.so": 0755,
	"licenses/qrcodegen.txt": 0644, profile + "qtcar.buildids": 0644, profile + "qtcar.layout": 0644, profile + "qtcar.appbox": 0644,
}

func extract(m Manifest, b []byte, dst string) error {
	if int64(len(b)) != m.Size || hash(b) != m.SHA {
		return bad
	}
	z, e := gzip.NewReader(bytes.NewReader(b))
	if e != nil {
		return e
	}
	defer z.Close()
	t := tar.NewReader(io.LimitReader(z, 64<<20))
	seen := map[string]bool{}
	for {
		h, e := t.Next()
		if e == io.EOF {
			break
		}
		if e != nil {
			return e
		}
		if h.Typeflag == tar.TypeDir {
			continue
		} // directories are never extracted
		name, ok := strings.CutPrefix(h.Name, "allplay-tesla/")
		mode := files[name]
		if !ok || mode == 0 || seen[name] || h.Typeflag != tar.TypeReg || h.Size < 1 || h.Size > 32<<20 || h.Mode&07022 != 0 || h.Mode&0111 != int64(mode&0111) {
			return bad
		}
		seen[name] = true
		path := filepath.Join(dst, name)
		if e = os.MkdirAll(filepath.Dir(path), 0755); e != nil {
			return e
		}
		f, e := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_WRONLY, mode)
		if e != nil {
			return e
		}
		_, e = io.CopyN(f, t, h.Size)
		closeErr := f.Close()
		if e != nil || closeErr != nil {
			return bad
		}
	}
	if len(seen) != len(files) {
		return bad
	}
	return os.WriteFile(dst+"/.rootssh-version", []byte(m.Commit+"\n"), 0644)
}
