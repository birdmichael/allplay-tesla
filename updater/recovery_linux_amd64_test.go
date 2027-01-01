package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func switched(t *testing.T) Transaction {
	t.Helper()
	setup(t)
	m, b := bundle(t, "")
	must(t, stage(m, b))
	must(t, activate(8, false, func(string) bool { return true }))
	j, e := transaction()
	must(t, e)
	return j
}

func TestInterruptedTrial(t *testing.T) {
	j := switched(t)
	put(t, store+"/settings", `{"Preview":true,"Future":42}`, 0600)
	must(t, bootRecovery())
	if inode(live) != j.NewDir {
		t.Fatal("first boot did not try update")
	}
	if finish(j, true) == nil {
		t.Fatal("stale transaction committed")
	}
	m, b := bundle(t, "")
	if stage(m, b) == nil {
		t.Fatal("overwrote pending backup")
	}
	must(t, bootRecovery())
	must(t, bootRecovery())
	if inode(live) != j.OldDir || !strings.Contains(read(store+"/settings"), `"Ignored":8`) || !strings.Contains(read(store+"/settings"), `"Future":42`) {
		t.Fatal("failed to restore and quarantine")
	}
}

func TestRecoveryIdentity(t *testing.T) {
	for _, which := range []string{"damaged", "replaced", "backup"} {
		t.Run(which, func(t *testing.T) {
			j := switched(t)
			switch which {
			case "damaged":
				must(t, os.Remove(live+"/bin/allplay-updater"))
				must(t, bootRecovery())
				if inode(live) != j.OldDir {
					t.Fatal("damaged update left live")
				}
				return
			case "replaced":
				must(t, os.Rename(live, live+".other"))
				for name, mode := range files {
					put(t, live+"/"+name, "new", mode)
				}
			case "backup":
				must(t, os.Remove(store+"/candidate/restart_media.sh"))
			}
			id := inode(live)
			if bootRecovery() == nil || inode(live) != id || read(store+"/pending") == "" {
				t.Fatal("unsafe recovery")
			}
		})
	}
}

func TestDecisionReplay(t *testing.T) {
	j := switched(t)
	must(t, os.Mkdir(store+"/previous.hash", 0700))
	if finish(j, true) == nil {
		t.Fatal("expected hash write failure")
	}
	must(t, os.Remove(store+"/previous.hash"))
	must(t, bootRecovery())
	if inode(live) != j.NewDir || read(store+"/previous.hash") != j.Old {
		t.Fatal("lost commit")
	}
	j = switched(t)
	must(t, os.Mkdir(store+"/settings", 0700))
	if finish(j, false) == nil || inode(live) != j.OldDir {
		t.Fatal("rollback must precede settings")
	}
	must(t, os.Remove(store+"/settings"))
	must(t, bootRecovery())
	if inode(live) != j.OldDir || read(store+"/pending") != "" {
		t.Fatal("repeated rollback")
	}
}

func TestFailedManualRollback(t *testing.T) {
	j := switched(t)
	must(t, finish(j, true))
	must(t, activate(8, true, func(string) bool { return true }))
	must(t, bootRecovery())
	must(t, bootRecovery())
	if inode(live) != j.NewDir || read(store+"/previous.hash") != j.Old || read(store+"/settings") != "" {
		t.Fatal("lost working version or ignored it")
	}
}

func TestForeignLock(t *testing.T) {
	j := switched(t)
	lock := filepath.Dir(live) + "/.rootssh-allplay.lock"
	must(t, os.Mkdir(lock, 0700))
	if bootRecovery() == nil || inode(live) != j.NewDir {
		t.Fatal("ignored foreign lock")
	}
	put(t, lock+"/updater", "1", 0600)
	must(t, bootRecovery())
	if _, e := os.Stat(lock); !os.IsNotExist(e) {
		t.Fatal("stale updater lock")
	}
}

func TestBootHook(t *testing.T) {
	setup(t)
	base := filepath.Dir(live)
	path := base + "/autostart.sh"
	put(t, path, "#!/bin/sh\necho original\n", 0700)
	must(t, prepareBoot(base))
	must(t, prepareBoot(base))
	hook := read(path)
	if strings.Count(hook, bootStart) != 1 {
		t.Fatal("duplicate hook")
	}
	local := strings.ReplaceAll(hook, home+"/.allplay-updates", store)
	run := func() (string, error) {
		out, e := exec.Command("/bin/sh", "-c", local).CombinedOutput()
		return strings.TrimSpace(string(out)), e
	}
	if out, e := run(); e != nil || out != "original" {
		t.Fatal(out, e)
	}
	put(t, store+"/pending", "{}", 0600)
	put(t, store+"/recover", "#!/bin/sh\necho unverified\n", 0600)
	if out, e := run(); e == nil || out != "" {
		t.Fatal("continued with wrong helper", out, e)
	}
}

func TestCommittedTrial(t *testing.T) {
	j := switched(t)
	must(t, bootRecovery())
	trial, e := transaction()
	must(t, e)
	must(t, finish(trial, true))
	must(t, bootRecovery())
	if inode(live) != j.NewDir || inode(store+"/previous") != j.OldDir || read(store+"/pending") != "" {
		t.Fatal("confirmed trial lost")
	}
}

func TestInvalidJournal(t *testing.T) {
	j := switched(t)
	j.Decision = "unknown"
	must(t, writeJSON("pending", j))
	if bootRecovery() == nil || inode(live) != j.NewDir || inode(store+"/candidate") != j.OldDir {
		t.Fatal("accepted invalid decision")
	}
}

func TestBootCleanup(t *testing.T) {
	setup(t)
	base := filepath.Dir(live)
	path := base + "/autostart.sh"
	put(t, path, "#!/bin/sh\necho original\n", 0700)
	must(t, prepareBoot(base))
	put(t, store+"/pending", "{}", 0600)
	cleanupBoot(base)
	if !strings.Contains(read(path), bootStart) {
		t.Fatal("removed active hook")
	}
	must(t, os.Remove(store+"/pending"))
	cleanupBoot(base)
	if read(path) != "#!/bin/sh\necho original" {
		t.Fatal("original script not restored")
	}
	put(t, path, "#!/other\n", 0700)
	if prepareBoot(base) == nil || read(path) != "#!/other" {
		t.Fatal("changed unsupported script")
	}
}
