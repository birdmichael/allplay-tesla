package main

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"syscall"
)

// A changed payload may still be our failed installation. Never exchange a
// directory replaced by an unrelated installer, even with identical files.
func (j Transaction) current() (old, intact bool, err error) {
	if !trusted(live) {
		return false, false, bad
	}
	d, e := inventory(live)
	id := inode(live)
	if e == nil && d == j.Old && (j.OldDir == 0 || j.OldDir == id) {
		return true, true, nil
	}
	if j.NewDir != 0 && j.NewDir == id {
		return false, e == nil && d == j.New, nil
	}
	if j.NewDir == 0 && e == nil && d == j.New {
		return false, true, nil
	}
	return false, false, bad
}

var errSettings = errors.New("更新设置待恢复")

// Preserve settings from a newer daemon, including fields unknown to this one.
func ignoreBuild(build int) error {
	settings := map[string]json.RawMessage{}
	b, e := os.ReadFile(store + "/settings")
	if os.IsNotExist(e) {
		return writeJSON("settings", State{Check: true, Download: true, Ignored: build})
	}
	if e != nil {
		return e
	}
	if json.Unmarshal(b, &settings) != nil || settings == nil {
		return bad
	}
	settings["Ignored"], e = json.Marshal(build)
	if e != nil {
		return e
	}
	return writeJSON("settings", settings)
}

// Persist the decision before any irreversible housekeeping. A retry resumes
// it even if another boot reports different health.
func finish(j Transaction, healthy bool) error {
	unlock, e := lockInstall()
	if e != nil {
		return e
	}
	defer unlock()
	recorded, e := transaction()
	if e != nil || recorded != j {
		return bad
	}
	old, intact, e := j.current()
	if e != nil {
		return e
	}
	prev := store + "/previous"
	slot := store + "/candidate"
	if j.Rollback {
		slot = prev
	}
	if !old {
		if _, err := os.Lstat(slot); os.IsNotExist(err) && !j.Rollback {
			slot = prev
		}
		backup, err := inventory(slot)
		if err != nil || backup != j.Old || (j.OldDir != 0 && inode(slot) != j.OldDir) {
			return bad
		}
	}
	if j.Decision == "" || (j.Decision == "commit" && !intact) {
		j.Decision = "restore"
		if healthy && !old && intact {
			j.Decision = "commit"
		}
		if e = writeJSON("pending", j); e != nil {
			return e
		}
	}
	if j.Decision == "commit" {
		if old {
			return bad
		}
		if slot != prev {
			if e = os.RemoveAll(prev); e != nil {
				return e
			}
			if e = os.Rename(slot, prev); e != nil {
				return e
			}
		}
		if e = atomic(store+"/previous.hash", []byte(j.Old), 0600); e != nil {
			return e
		}
	} else if !old {
		if e = exchange(live, slot); e != nil {
			return e
		}
	}
	if e = syncBoth(); e != nil {
		return e
	}
	if j.Decision == "restore" && !j.Rollback || j.Decision == "commit" && j.Rollback {
		if e = ignoreBuild(j.Build); e != nil {
			// The verified version is already durable. Allow it to boot while
			// pending blocks further installs until settings can be repaired.
			return errors.Join(errSettings, e)
		}
	}
	if e = durableRemove(store + "/pending"); e != nil {
		return e
	}
	if live == home+"/live" {
		cleanupBoot(home)
	}
	return nil
}

// Run before the original persistent startup script. Only the first boot
// may try an unconfirmed build. The old helper remains outside both slots.
func bootRecovery() error {
	j, e := transaction()
	if os.IsNotExist(e) {
		return nil
	}
	if e != nil {
		return e
	}
	old, intact, e := j.current()
	if e != nil {
		return e
	}
	if old || !intact || j.Trial || j.Decision != "" {
		e = finish(j, false)
		if errors.Is(e, errSettings) {
			return nil
		}
		return e
	}
	unlock, e := lockInstall()
	if e != nil {
		return e
	}
	defer unlock()
	slot := store + "/candidate"
	if j.Rollback {
		slot = store + "/previous"
	}
	if d, err := inventory(slot); err != nil || d != j.Old || (j.OldDir != 0 && inode(slot) != j.OldDir) {
		return bad
	}
	j.Trial = true
	return writeJSON("pending", j)
}

// /home may be noexec. Use a private copy of the previously running updater
// and check its digest before use. Run in a subshell to preserve caller state.
const bootStart = "# allplay recovery v1\n"
const bootEnd = "# end allplay recovery\n"

func bootHook(digest string) string {
	return bootStart + `if [ -e /home/allplay-tesla/.allplay-updates/pending ]; then
 (
  set -eu
  PATH=/sbin:/usr/sbin:/bin:/usr/bin
  export PATH
  umask 077
  work=$(mktemp -d /tmp/.allplay-recover.XXXXXXXX) || exit 1
  trap 'rm -rf "$work"' EXIT
  cp /home/allplay-tesla/.allplay-updates/recover "$work/updater" || exit 1
  sum=$(sha256sum "$work/updater") || exit 1
  [ "${sum%% *}" = "` + digest + `" ] || exit 1
  chmod 700 "$work/updater" || exit 1
  "$work/updater" --recover-boot
 ) || exit 1
fi
` + bootEnd
}

func prepareBoot(base string) error {
	path := filepath.Join(base, "autostart.sh")
	st, e := os.Lstat(path)
	if e != nil || !st.Mode().IsRegular() || st.Mode()&0022 != 0 || st.Sys().(*syscall.Stat_t).Uid != uint32(os.Geteuid()) {
		return bad
	}
	script, e := os.ReadFile(path)
	if e != nil {
		return e
	}
	first, body, ok := strings.Cut(string(script), "\n")
	if !ok || (first != "#!/bin/sh" && first != "#!/bin/bash") {
		return bad
	}
	if strings.HasPrefix(body, bootStart) {
		_, body, ok = strings.Cut(body, bootEnd)
		if !ok {
			return bad
		}
	}
	helper, e := os.ReadFile("/proc/self/exe")
	if e != nil {
		return e
	}
	if e = atomic(store+"/recover", helper, 0600); e != nil {
		return e
	}
	return atomic(path, []byte(first+"\n"+bootHook(hash(helper))+body), st.Mode().Perm())
}

// This is optional housekeeping. If interrupted, the hook is inert without
// pending. Never remove an entry changed by another installer.
func cleanupBoot(base string) {
	if _, e := os.Lstat(store + "/pending"); !os.IsNotExist(e) {
		return
	}
	path := filepath.Join(base, "autostart.sh")
	st, e := os.Lstat(path)
	if e != nil || !st.Mode().IsRegular() || st.Mode()&0022 != 0 || st.Sys().(*syscall.Stat_t).Uid != uint32(os.Geteuid()) {
		return
	}
	script, e := os.ReadFile(path)
	if e != nil {
		return
	}
	first, body, ok := strings.Cut(string(script), "\n")
	if !ok || !strings.HasPrefix(body, bootStart) {
		return
	}
	helper, e := os.ReadFile(store + "/recover")
	if e != nil {
		return
	}
	rest, ok := strings.CutPrefix(body, bootHook(hash(helper)))
	if !ok {
		return
	}
	if atomic(path, []byte(first+"\n"+rest), st.Mode().Perm()) == nil {
		_ = durableRemove(store + "/recover")
	}
}
