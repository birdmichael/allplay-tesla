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
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

var releases = "https://github.com/birdmichael/allplay-tesla/releases/"

// Built-in HTTPS GitHub acceleration prefixes tried in order before falling
// back to direct github.com. Every source is subject to the same Ed25519
// manifest signature and SHA-256 package verification.
var defaultMirrors = []string{
	"https://gh-proxy.org/",
	"https://gh-proxy.com/",
	"https://ghproxy.net/",
	"",
}

// Configurable timeouts per source (overridable in tests).
var (
	sourceDialTimeout     = 8 * time.Second
	sourceHeaderTimeout   = 10 * time.Second
	manifestSourceTimeout = 20 * time.Second
	packageSourceTimeout  = 90 * time.Second
	baseTransport         *http.Transport
)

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

func parseMirrors(raw string) []string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		out := make([]string, len(defaultMirrors))
		copy(out, defaultMirrors)
		return out
	}
	var out []string
	seen := map[string]bool{}
	hasDirect := false
	for _, part := range strings.Split(raw, ",") {
		p := strings.TrimSpace(part)
		if p == "" {
			continue
		}
		if strings.EqualFold(p, "direct") || strings.EqualFold(p, "none") {
			if !seen[""] {
				out = append(out, "")
				seen[""] = true
			}
			hasDirect = true
			continue
		}
		u, err := url.Parse(p)
		if err != nil || u.Scheme != "https" || u.Hostname() == "" || u.User != nil {
			continue
		}
		if !strings.HasSuffix(p, "/") {
			p += "/"
		}
		if !seen[p] {
			out = append(out, p)
			seen[p] = true
		}
	}
	if !hasDirect && !seen[""] {
		out = append(out, "")
	}
	return out
}

func configuredMirrors() []string {
	return parseMirrors(os.Getenv("ALLPLAY_UPDATE_MIRRORS"))
}

func sourceURL(prefix, target string) string {
	if prefix == "" {
		return target
	}
	return prefix + target
}

func sourceLabel(prefix string) string {
	if prefix == "" {
		return "github.com"
	}
	if u, err := url.Parse(prefix); err == nil && u.Hostname() != "" {
		return u.Hostname()
	}
	return "mirror"
}

func newSourceClient(prefix string, totalTimeout time.Duration) *http.Client {
	mirrorHost := ""
	if prefix != "" {
		if u, err := url.Parse(prefix); err == nil {
			mirrorHost = strings.ToLower(u.Hostname())
		}
	}
	var tr *http.Transport
	if baseTransport != nil {
		tr = baseTransport.Clone()
	} else {
		tr = &http.Transport{
			Proxy: http.ProxyFromEnvironment,
		}
	}
	tr.DialContext = (&net.Dialer{Timeout: sourceDialTimeout}).DialContext
	tr.TLSHandshakeTimeout = sourceDialTimeout
	tr.ResponseHeaderTimeout = sourceHeaderTimeout
	return &http.Client{
		Transport: tr,
		Timeout:   totalTimeout,
		CheckRedirect: func(r *http.Request, via []*http.Request) error {
			h := strings.ToLower(r.URL.Hostname())
			allowed := h == "github.com" || strings.HasSuffix(h, ".githubusercontent.com")
			if !allowed && mirrorHost != "" {
				allowed = h == mirrorHost || strings.HasSuffix(h, "."+mirrorHost)
			}
			if len(via) > 6 || r.URL.Scheme != "https" || !allowed {
				return bad
			}
			return nil
		},
	}
}

func getWithClient(c *http.Client, targetURL string, n int64) ([]byte, error) {
	r, e := c.Get(targetURL)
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

func fetchVerifiedLatest(channel string) (Manifest, []byte, []byte, error) {
	target := releases + "latest/download/" + manifestName()
	if channel == "stable" {
		target = releases + "download/allplay-stable/" + manifestName()
	}
	var lastErr error
	for _, prefix := range configuredMirrors() {
		c := newSourceClient(prefix, manifestSourceTimeout)
		b, e := getWithClient(c, sourceURL(prefix, target), 32768)
		if e != nil {
			log.Printf("updater manifest source=%s err=%v", sourceLabel(prefix), e)
			lastErr = e
			continue
		}
		s, e := getWithClient(c, sourceURL(prefix, target+".sig"), 64)
		if e != nil {
			log.Printf("updater signature source=%s err=%v", sourceLabel(prefix), e)
			lastErr = e
			continue
		}
		m, e := verify(b, s, channel)
		if e != nil {
			log.Printf("updater manifest verify failed source=%s", sourceLabel(prefix))
			lastErr = e
			continue
		}
		return m, b, s, nil
	}
	if lastErr == nil {
		lastErr = errors.New("无法获取发布清单，稍后重试")
	}
	return Manifest{}, nil, nil, lastErr
}

func downloadVerified(m Manifest) ([]byte, error) {
	target := fmt.Sprintf("%sdownload/atom-%d-%s/%s", releases, m.Build, m.Commit[:10], m.Asset)
	var lastErr error
	for _, prefix := range configuredMirrors() {
		c := newSourceClient(prefix, packageSourceTimeout)
		b, e := getWithClient(c, sourceURL(prefix, target), m.Size)
		if e != nil {
			log.Printf("updater package source=%s err=%v", sourceLabel(prefix), e)
			lastErr = e
			continue
		}
		if int64(len(b)) != m.Size || hash(b) != m.SHA {
			log.Printf("updater package digest mismatch source=%s", sourceLabel(prefix))
			lastErr = bad
			continue
		}
		return b, nil
	}
	if lastErr == nil {
		lastErr = errors.New("下载失败，稍后重试")
	}
	return nil, lastErr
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
