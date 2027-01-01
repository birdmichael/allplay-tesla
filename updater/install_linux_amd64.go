package main

import (
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"unsafe"
)

const home = "/home/allplay-tesla"

var live = home + "/live"
var store string

func trusted(dir string) bool {
	s, e := os.Lstat(dir)
	return e == nil && s.IsDir() && s.Mode()&0022 == 0 && s.Sys().(*syscall.Stat_t).Uid == uint32(os.Geteuid())
}
func writable() bool {
	var st syscall.Statfs_t
	return syscall.Statfs(store, &st) == nil && st.Bavail*uint64(st.Bsize) > 96<<20
}
func atomic(path string, b []byte, mode os.FileMode) error {
	f, e := os.CreateTemp(filepath.Dir(path), ".write-")
	if e != nil {
		return e
	}
	defer os.Remove(f.Name())
	if _, e = f.Write(b); e == nil {
		e = f.Chmod(mode)
	}
	if e == nil {
		e = f.Sync()
	}
	closeErr := f.Close()
	if e != nil {
		return e
	}
	if closeErr != nil {
		return closeErr
	}
	if e = os.Rename(f.Name(), path); e != nil {
		return e
	}
	return syncDir(filepath.Dir(path))
}
func syncDir(path string) error {
	f, e := os.Open(path)
	if e != nil {
		return e
	}
	defer f.Close()
	return f.Sync()
}

// Linux x86-64 renameat2(RENAME_EXCHANGE). Never leave live absent.
func exchange(a, b string) error { return renameFlags(a, b, 2) }
func renameFlags(a, b string, flags uintptr) error {
	x, _ := syscall.BytePtrFromString(a)
	y, _ := syscall.BytePtrFromString(b)
	const atFDCWD = ^uintptr(99)
	_, _, e := syscall.Syscall6(316, atFDCWD, uintptr(unsafe.Pointer(x)), atFDCWD, uintptr(unsafe.Pointer(y)), flags, 0)
	if e != 0 {
		return e
	}
	return nil
}
func inventory(root string) (string, error) {
	if !trusted(root) {
		return "", bad
	}
	names := []string{}
	for name := range files {
		names = append(names, name)
	}
	sort.Strings(names)
	h := sha256.New()
	for _, name := range names {
		path := filepath.Join(root, name)
		real, e := filepath.EvalSymlinks(path)
		if e != nil || real != path {
			return "", bad
		}
		s, e := os.Stat(path)
		if e != nil || !s.Mode().IsRegular() || s.Mode()&0022 != 0 || s.Mode()&0111 != files[name]&0111 || s.Size() == 0 {
			return "", bad
		}
		fmt.Fprintf(h, "%s %d %d\n", name, s.Mode(), s.Size())
		f, e := os.Open(path)
		if e != nil {
			return "", e
		}
		_, e = io.Copy(h, f)
		f.Close()
		if e != nil {
			return "", e
		}
	}
	return fmt.Sprintf("%x", h.Sum(nil)), nil
}
func preserve(src, dst string) error {
	for _, name := range []string{"identity", "phone-state", "wired-pair"} {
		from, to := src+"/"+name, dst+"/"+name
		if e := os.RemoveAll(to); e != nil {
			return e
		}
		s, e := os.Lstat(from)
		if os.IsNotExist(e) {
			continue
		}
		if e != nil || !s.IsDir() {
			return bad
		}
		e = filepath.WalkDir(from, func(path string, d fs.DirEntry, err error) error {
			if err != nil {
				return err
			}
			target := to + strings.TrimPrefix(path, from)
			st, e := d.Info()
			if e != nil {
				return e
			}
			if d.IsDir() {
				e = os.Mkdir(target, 0700)
			} else if st.Mode().IsRegular() && st.Size() < 16<<20 {
				in, e1 := os.Open(path)
				if e1 != nil {
					return e1
				}
				defer in.Close()
				out, e1 := os.OpenFile(target, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
				if e1 != nil {
					return e1
				}
				_, e = io.Copy(out, in)
				if closeErr := out.Close(); e == nil {
					e = closeErr
				}
			} else {
				return bad
			}
			if e != nil {
				return e
			}
			u := st.Sys().(*syscall.Stat_t)
			return os.Chown(target, int(u.Uid), int(u.Gid))
		})
		if e != nil {
			return e
		}
	}
	return nil
}

type Transaction struct {
	Old, New       string
	Build          int
	Rollback       bool
	OldDir, NewDir uint64
	Trial          bool
	Decision       string
}

func writeJSON(name string, v any) error {
	b, e := json.Marshal(v)
	if e != nil {
		return e
	}
	return atomic(store+"/"+name, b, 0600)
}
func transaction() (Transaction, error) {
	var j Transaction
	b, e := os.ReadFile(store + "/pending")
	if e != nil {
		return j, e
	}
	e = json.Unmarshal(b, &j)
	if e != nil || j.New == "" || j.Old == "" || j.Old == j.New || j.Build < 1 ||
		(j.Decision != "" && j.Decision != "commit" && j.Decision != "restore") {
		return j, bad
	}
	return j, nil
}
func lockInstall() (func(), error) {
	lock := filepath.Dir(live) + "/.rootssh-allplay.lock"
	// Publish the marker and directory together, including across power loss.
	tmp := store + "/install.lock"
	if e := os.Mkdir(tmp, 0700); e != nil && !os.IsExist(e) {
		return nil, e
	}
	if !trusted(tmp) {
		return nil, bad
	}
	if e := atomic(tmp+"/updater", []byte("1"), 0600); e != nil {
		return nil, e
	}
	if e := renameFlags(tmp, lock, 1); e != nil {
		if e != syscall.EEXIST || !trusted(lock) || read(lock+"/updater") != "1" {
			return nil, errors.New("安装目录正在使用")
		}
		if e = os.RemoveAll(tmp); e != nil {
			return nil, e
		}
	}
	return func() {
		if os.Rename(lock, tmp) == nil {
			os.RemoveAll(tmp)
		}
	}, nil
}
func stage(m Manifest, b []byte) error {
	if _, e := transaction(); !os.IsNotExist(e) {
		return bad
	}
	dst := store + "/candidate"
	if !writable() {
		return errors.New("可用空间不足")
	}
	if e := os.RemoveAll(dst); e != nil {
		return e
	}
	if e := os.Mkdir(dst, 0755); e != nil {
		return e
	}
	if e := extract(m, b, dst); e != nil {
		return e
	}
	return nil
}
func activate(number int, rollback bool, guard func(string) bool) error {
	unlock, e := lockInstall()
	if e != nil {
		return e
	}
	defer unlock()
	if _, e = transaction(); !os.IsNotExist(e) {
		return bad
	}
	slot := store + "/candidate"
	if rollback {
		slot = store + "/previous"
	}
	old, e := inventory(live)
	if e != nil {
		return e
	}
	next, e := inventory(slot)
	if e != nil || next == old {
		return bad
	}
	if rollback && next != read(store+"/previous.hash") {
		return bad
	}
	if !writable() {
		return errors.New("可用空间不足")
	}
	if e = preserve(live, slot); e != nil {
		return e
	}
	if e = syncTree(slot); e != nil {
		return e
	}
	if !guard(slot) {
		return errors.New("请检查固件、P 挡、静止状态及投屏连接")
	}
	if live == home+"/live" {
		if e = prepareBoot(home); e != nil {
			return e
		}
		defer cleanupBoot(home)
		// Copying the recovery helper can take time. Recheck before switching.
		if !guard(slot) {
			return errors.New("安装条件已变化，请重试")
		}
	}
	j := Transaction{Old: old, New: next, Build: number, Rollback: rollback, OldDir: inode(live), NewDir: inode(slot)}
	if j.OldDir == 0 || j.NewDir == 0 {
		return bad
	}
	if e = writeJSON("pending", j); e != nil {
		return e
	}
	if e = exchange(live, slot); e != nil {
		return errors.Join(e, durableRemove(store+"/pending"))
	}
	return syncBoth()
}
func syncBoth() error {
	if e := syncDir(filepath.Dir(live)); e != nil {
		return e
	}
	return syncDir(store)
}
func inode(path string) uint64 {
	st, e := os.Lstat(path)
	if e != nil {
		return 0
	}
	return st.Sys().(*syscall.Stat_t).Ino
}
func syncTree(dir string) error {
	var dirs []string
	e := filepath.WalkDir(dir, func(path string, d fs.DirEntry, e error) error {
		if e != nil {
			return e
		}
		if d.IsDir() {
			dirs = append(dirs, path)
			return nil
		}
		if d.Type().IsRegular() {
			return syncDir(path)
		}
		return bad
	})
	if e != nil {
		return e
	}
	for i := len(dirs) - 1; i >= 0; i-- {
		if e = syncDir(dirs[i]); e != nil {
			return e
		}
	}
	return syncDir(filepath.Dir(dir))
}
func durableRemove(path string) error {
	if e := os.Remove(path); e != nil && !os.IsNotExist(e) {
		return e
	}
	return syncDir(filepath.Dir(path))
}
