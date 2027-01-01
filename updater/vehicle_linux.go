package main

import (
	"bytes"
	"context"
	"encoding/hex"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

func read(path string) string { b, _ := os.ReadFile(path); return strings.TrimSpace(string(b)) }
func maps() string {
	pid, e := strconv.Atoi(read("/run/service/qtcar/qtcar.pid"))
	if e != nil || pid <= 1 {
		return ""
	}
	return read(fmt.Sprintf("/proc/%d/maps", pid))
}
func compatible(dir string) bool {
	if !regexp.MustCompile("(?i)model name.*Intel.*Atom").MatchString(read("/proc/cpuinfo")) {
		return false
	}
	list := maps()
	ids := read(dir + "/" + profile + "qtcar.buildids")
	for key, lib := range map[string]string{"GUI": "libQtCarGUI", "FRAMEWORK": "libQtCarUIFramework", "QTCORE": "libQtCore"} {
		m := regexp.MustCompile("(?m)^ALLPLAY_QTCAR_" + key + "_BUILD_ID=([a-f0-9]{40})$").FindStringSubmatch(ids)
		if m == nil {
			return false
		}
		path := ""
		for _, line := range strings.Split(list, "\n") {
			if strings.Contains(line, "/"+lib+".so.") {
				fields := strings.Fields(line)
				if len(fields) != 6 || path != "" && path != fields[5] {
					return false
				}
				path = fields[5]
			}
		}
		f, e := os.Open(path)
		if e != nil {
			return false
		}
		b, e := io.ReadAll(io.LimitReader(f, 65536))
		f.Close()
		note, _ := hex.DecodeString("040000001400000003000000474e5500" + m[1])
		if e != nil || !bytes.HasPrefix(b, []byte("\x7fELF\x02\x01")) || !bytes.Contains(b, note) {
			return false
		}
	}
	return true
}
func value(key string) string {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	b, e := exec.CommandContext(ctx, "/usr/local/bin/lv", key, "1").Output()
	if e != nil {
		return ""
	}
	return strings.TrimSuffix(string(b), "\n")
}
var zeroSpeedPattern = regexp.MustCompile(`^"0(\.0+)?"$`)

func invalidValue(v string) bool {
	// Empty output also represents a failed or timed-out command.
	return v == "<invalid>" || v == `"<invalid>"`
}

func isParked(speed, gear, parkBrake string) bool {
	zero := zeroSpeedPattern.MatchString(speed)
	if zero && gear == `"P"` {
		return true
	}
	// On Atom 2026.26.200.11 while parked/charging, VAPI_shiftState and
	// VAPI_vehicleSpeed can return <invalid> while VAPI_parkBrakeApplied is true.
	// Never override a valid non-P gear or non-zero vehicle speed.
	if (gear == `"P"` || invalidValue(gear)) && (zero || invalidValue(speed)) &&
		(parkBrake == `"true"` || parkBrake == "true") {
		return true
	}
	return false
}

func parked() bool {
	speed := value("VAPI_vehicleSpeed")
	gear := value("VAPI_shiftState")
	if zeroSpeedPattern.MatchString(speed) && gear == `"P"` {
		return true
	}
	return isParked(speed, gear, value("VAPI_parkBrakeApplied"))
}

type pulse struct {
	sync.Mutex
	last, since time.Time
	pid         int32
}

func (p *pulse) record(pid int32, idle bool) {
	p.Lock()
	defer p.Unlock()
	now := time.Now()
	if !idle {
		p.since = time.Time{}
	} else if p.pid != pid || p.since.IsZero() || now.Sub(p.last) > 2500*time.Millisecond {
		p.since = now
	}
	p.last = now
	p.pid = pid
}
func (p *pulse) idle() bool {
	p.Lock()
	defer p.Unlock()
	return !p.since.IsZero() && time.Since(p.since) >= 10*time.Second && time.Since(p.last) < 2200*time.Millisecond
}
func (p *pulse) alive() int32 {
	p.Lock()
	defer p.Unlock()
	if time.Since(p.last) > 2500*time.Millisecond {
		return 0
	}
	return p.pid
}

var receiver, viewer pulse

const socket = "/run/allplay-update.sock"

type commandQueue struct {
	mu     sync.Mutex
	busy   bool
	ch     chan byte
	onBusy func()
}

func newCommandQueue(onBusy func()) *commandQueue {
	return &commandQueue{ch: make(chan byte, 4), onBusy: onBusy}
}

func (q *commandQueue) setBusy(busy bool) {
	q.mu.Lock()
	q.busy = busy
	q.mu.Unlock()
}

func isSettingCommand(c byte) bool {
	switch c {
	case 'a', 't', 'x', 's', 'o':
		return true
	}
	return false
}

func (q *commandQueue) enqueue(c byte) bool {
	q.mu.Lock()
	busy := q.busy
	q.mu.Unlock()
	if busy && !isSettingCommand(c) {
		if q.onBusy != nil {
			q.onBusy()
		}
		return false
	}
	select {
	case q.ch <- c:
		return true
	default:
		if q.onBusy != nil {
			q.onBusy()
		}
		return false
	}
}

func listen(commands *commandQueue) error {
	os.Remove(socket)
	c, e := net.ListenUnixgram("unixgram", &net.UnixAddr{Name: socket, Net: "unixgram"})
	if e != nil {
		return e
	}
	raw, e := c.SyscallConn()
	if e != nil {
		return e
	}
	var err error
	if e = raw.Control(func(fd uintptr) { err = syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_PASSCRED, 1) }); e != nil {
		return e
	}
	if err != nil {
		return err
	}
	if e = os.Chmod(socket, 0666); e != nil {
		return e
	}
	go func() {
		b, oob := make([]byte, 2), make([]byte, 128)
		for {
			n, k, _, _, e := c.ReadMsgUnix(b, oob)
			if e != nil {
				return
			}
			if n != 1 {
				continue
			}
			msgs, e := syscall.ParseSocketControlMessage(oob[:k])
			if e != nil || len(msgs) != 1 {
				continue
			}
			cred, e := syscall.ParseUnixCredentials(&msgs[0])
			if e != nil {
				continue
			}
			rx := b[0] == 'I' || b[0] == 'B'
			name := "carplay-view"
			if rx {
				name = "carplay-allplay"
			}
			exe := fmt.Sprintf("/proc/%d/exe", cred.Pid)
			path, e := os.Readlink(exe)
			if e != nil || path != runtimeDir+"/bin/"+name {
				continue
			}
			p := &viewer
			if rx {
				p = &receiver
			}
			if p.alive() != cred.Pid && !sameFile(exe, live+"/bin/"+name) {
				continue
			}
			p.record(cred.Pid, b[0] == 'I')
			if !rx && b[0] != 'V' {
				commands.enqueue(b[0])
			}
		}
	}()
	return nil
}
func sameFile(a, b string) bool {
	x, e := os.ReadFile(a)
	if e != nil || len(x) == 0 {
		return false
	}
	y, e := os.ReadFile(b)
	return e == nil && bytes.Equal(x, y)
}
