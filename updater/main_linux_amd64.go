package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

const runtimeDir = "/tmp/allplay-tesla"

func locate(base, run string) (string, error) {
	dest := base + "/live"
	if !trusted(run) {
		return "", bad
	}
	if _, e := os.Lstat(base); os.IsNotExist(e) {
		return run, nil
	}
	if !trusted(base) {
		return "", bad
	}
	_, l := os.Lstat(dest)
	script, a := os.Lstat(base + "/autostart.sh")
	if os.IsNotExist(l) && os.IsNotExist(a) {
		return run, nil
	}
	if !trusted(dest) || a != nil || !script.Mode().IsRegular() || !regexp.MustCompile(`(?m)^[ \t]*[^#\s].*/live([^a-zA-Z0-9_-]|$)`).MatchString(read(base+"/autostart.sh")) {
		return "", bad
	}
	for _, name := range []string{"allplay-updater", "carplay-allplay", "carplay-view", "allplay-rootd"} {
		if !sameFile(run+"/bin/"+name, dest+"/bin/"+name) {
			return "", bad
		}
	}
	return dest, nil
}

type State struct {
	Check, Download, Install, Preview bool
	Last                              int64
	Ignored, Highest                  int
	Data, Signature                   []byte
}
type app struct {
	State
	mu              sync.Mutex
	busy            bool
	lastMsg         string
	current         int
	m               Manifest
	ready, previous bool
	retry           time.Time
}

func (a *app) channel() string {
	if a.Preview {
		return "preview"
	}
	return "stable"
}
func (a *app) save() error { return writeJSON("settings", a.State) }
func (a *app) available() bool {
	return a.m.Build > a.current && a.m.Build >= a.Highest && a.m.Build != a.Ignored
}
func (a *app) setBusy(busy bool) {
	a.mu.Lock()
	a.busy = busy
	a.mu.Unlock()
}
func (a *app) lastMessage() string {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.lastMsg == "" {
		return "更新服务就绪"
	}
	return a.lastMsg
}
func (a *app) formatStatusLocked(msg string) string {
	f := 128
	for i, v := range []bool{a.Check, a.Download, a.Install, a.Preview, a.available(), a.ready, a.previous} {
		if v {
			f |= 1 << i
		}
	}
	if a.busy {
		f |= 256
	}
	notes := strings.Join(strings.Fields(a.m.Notes), " ")
	if len([]rune(notes)) > 32 {
		notes = string([]rune(notes)[:32]) + "…"
	}
	v := a.m.Version
	if v == "" {
		v = "-"
	}
	which := "开机副本"
	if live == runtimeDir {
		which = "临时副本"
	}
	return fmt.Sprintf("%d %d %d %s %s · %s\n%s\n", f, a.m.Build, a.Last, v, which, msg, notes)
}
func (a *app) show(msg string) {
	a.mu.Lock()
	a.lastMsg = msg
	line := a.formatStatusLocked(msg)
	a.mu.Unlock()
	status(line)
}
func (a *app) showBusyNotice() {
	a.mu.Lock()
	line := a.formatStatusLocked("正在执行上一项操作，请稍候")
	a.mu.Unlock()
	status(line)
}
func status(s string) {
	if e := atomic("/run/allplay-update.status", []byte(s), 0644); e != nil {
		log.Print(e)
	}
}
func (a *app) check() error {
	a.show("正在检查更新")
	m, b, s, e := fetchVerifiedLatest(a.channel())
	if e != nil {
		if errors.Is(e, bad) {
			return bad
		}
		return errors.New("无法获取发布清单，稍后重试")
	}
	same := a.ready && a.m.SHA == m.SHA
	a.m = m
	a.Data = b
	a.Signature = s
	a.Last = time.Now().Unix()
	a.ready = same && a.available()
	if a.available() {
		a.Highest = m.Build
		a.show(fmt.Sprintf("有新版本  %.1f MiB", float64(m.Size)/(1<<20)))
	} else if m.Build == a.Ignored {
		a.show("已忽略此版本")
	} else {
		a.show("没有更高版本")
	}
	return a.save()
}
func (a *app) fetch() error {
	if !a.available() || !writable() {
		return errors.New("无可用更新或空间不足")
	}
	a.show("正在下载并校验")
	b, e := downloadVerified(a.m)
	if e != nil {
		if errors.Is(e, bad) {
			return bad
		}
		return errors.New("下载失败，稍后重试")
	}
	if int64(len(b)) != a.m.Size || hash(b) != a.m.SHA {
		return bad
	}
	if e = atomic(store+"/package", b, 0600); e != nil {
		return e
	}
	a.ready = true
	a.show("已下载，等待安装")
	return nil
}
func (a *app) install(rollback bool) error {
	if !receiver.idle() || viewer.alive() == 0 {
		return errors.New("请断开投屏并等待 10 秒")
	}
	// Avoid unpacking and syncing the candidate on every automatic retry.
	// activate still checks fresh vehicle state immediately before exchange.
	if !parked() {
		return errors.New("未确认 P 挡和零速，请驻车后重试")
	}
	n := a.current
	if !rollback {
		m, e := verify(a.Data, a.Signature, a.channel())
		if e != nil || !a.available() || m != a.m {
			return bad
		}
		b, e := os.ReadFile(store + "/package")
		if e != nil {
			return e
		}
		if e = stage(m, b); e != nil {
			return e
		}
		n = m.Build
	}
	a.show("正在检查安装位置和车况")
	e := activate(n, rollback, func(slot string) bool {
		dir, e := locate(home, runtimeDir)
		return e == nil && dir == live && sameFile("/proc/self/exe", live+"/bin/allplay-updater") && compatible(slot) && parked() && receiver.idle() && viewer.alive() != 0
	})
	if e != nil {
		return e
	}

	return nil
}
func (a *app) command(c byte) error {
	switch c {
	case 'c':
		return a.check()
	case 'd':
		return a.fetch()
	case 'i':
		return a.install(false)
	case 'r':
		if !a.previous {
			return bad
		}
		return a.install(true)
	case 'o':
		if !a.available() {
			return bad
		}
		a.Ignored = a.m.Build
		a.ready = false
	case 's':
		a.Preview = !a.Preview
		a.Last = 0
		a.Data = nil
		a.Signature = nil
		a.ready = false
		a.m = Manifest{}
		a.Install = false
	case 'a':
		a.Check = !a.Check
	case 't':
		a.Download = !a.Download
	case 'x':
		a.Install = !a.Install
	default:
		return bad
	}
	a.retry = time.Time{}
	if e := a.save(); e != nil {
		return e
	}
	a.show("设置已保存")
	return nil
}
func (a *app) auto(now time.Time) byte {
	if now.Before(a.retry) {
		return 0
	}
	if a.Check && (now.Unix()-a.Last >= 86400 || a.Last > now.Unix()) {
		return 'c'
	}
	if receiver.idle() && a.available() {
		if !a.ready && a.Download {
			return 'd'
		}
		if a.ready && a.Install {
			return 'i'
		}
	}
	return 0
}
func healthy() bool {
	var last [2]int32
	count := 0
	for i := 0; i < 150; i++ {
		time.Sleep(time.Second)
		ids := [2]int32{receiver.alive(), viewer.alive()}
		if ids[0] != 0 && ids[1] != 0 && last == ids && strings.Contains(maps(), "/AllPlayView/libAllPlayView.so") {
			if _, e := os.Stat("/run/allplay-rootd.sock"); e == nil {
				count++
				if count >= 15 && compatible(live) && sameFile(live+"/apps/AllPlayView/libAllPlayView.so", "/usr/tesla/UI/apps/AllPlayView/libAllPlayView.so") {
					return true
				}
				continue
			}
		}
		last = ids
		count = 0
	}
	return false
}
func run() error {
	lock, e := os.OpenFile("/run/allplay-update.lock", os.O_CREATE|os.O_RDWR, 0600)
	if e != nil {
		return e
	}
	defer lock.Close()
	if syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		return nil
	}
	status("0 0 0 - 无法确认安装来源或版本冲突\n")
	live, e = locate(home, runtimeDir)
	if e != nil {
		return e
	}
	if !sameFile("/proc/self/exe", live+"/bin/allplay-updater") {
		return bad
	}
	store = filepath.Dir(live) + "/.allplay-updates"
	if e = os.MkdirAll(store, 0700); e != nil || !trusted(store) {
		return bad
	}
	n, e := strconv.Atoi(build)
	if e != nil || n < 1 || len(publicKey) != 64 {
		status("0 0 0 - 发布方尚未配置签名公钥\n")
		return bad
	}
	a := app{current: n, State: State{Check: true, Download: true}}
	if b, e := os.ReadFile(store + "/settings"); e == nil {
		if json.Unmarshal(b, &a.State) != nil {
			return bad
		}
	} else if !os.IsNotExist(e) {
		return e
	}
	cmds := newCommandQueue(func() { a.showBusyNotice() })
	if e = listen(cmds); e != nil {
		return e
	}
	if j, e := transaction(); e == nil {
		status("0 0 0 - 正在验证启动状态\n")
		d, err := inventory(live)
		if err != nil {
			return err
		}
		ok := d == j.New && healthy()
		if !ok || j.Rollback {
			a.Ignored = j.Build
		}
		if e = a.save(); e != nil {
			log.Print(e)
		}
		if e = finish(j, ok); e != nil {
			return e
		}
		if !ok && d == j.New {
			status("0 0 0 - 启动验证失败，已恢复旧版，下次启动生效\n")
			return nil
		}
	} else if !os.IsNotExist(e) {
		return e
	}
	a.previous = read(store+"/previous.hash") != ""
	a.m, _ = verify(a.Data, a.Signature, a.channel())
	if a.available() {
		b, _ := os.ReadFile(store + "/package")
		a.ready = hash(b) == a.m.SHA
	}
	if a.ready {
		a.show("已下载，等待安装")
	} else {
		a.show("更新服务就绪")
	}
	tick := time.NewTicker(15 * time.Second)
	defer tick.Stop()
	for {
		var c byte
		select {
		case c = <-cmds.ch:
		case now := <-tick.C:
			c = a.auto(now)
		}
		if c == 0 {
			continue
		}
		cmds.setBusy(true)
		a.setBusy(true)
		e = a.command(c)
		if _, err := transaction(); !os.IsNotExist(err) {
			cmds.setBusy(false)
			a.setBusy(false)
			status("0 0 0 - 已写入原安装目录，下次启动验证\n")
			return nil
		}
		cmds.setBusy(false)
		a.setBusy(false)
		if e != nil {
			log.Print(e)
			msg := "操作失败，请检查安装和存储"
			if len(e.Error()) < 110 && !strings.Contains(e.Error(), "/") {
				msg = e.Error()
			}
			a.show(msg)
			a.retry = time.Now().Add(15 * time.Minute)
		} else {
			a.show(a.lastMessage())
			a.retry = time.Time{}
		}
	}
}
func main() {
	if e := run(); e != nil {
		log.Print(e)
	}
}
