// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bufio"
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

// gone: the process has ended (a zombie of a parent that does not reap counts).
func gone(pid int) bool {
	b, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
	if err != nil {
		return true
	}
	s := string(b)
	i := strings.LastIndexByte(s, ')')
	return i < 0 || i+2 >= len(s) || s[i+2] == 'Z' || s[i+2] == 'X'
}

// A `fwprep dmg` whose ikernel process is killed (the guest powered off during an extraction
// or its preflight) ends with it.
func TestEndWithParent(t *testing.T) {
	cmd := exec.Command(os.Args[0], "-test.run=^TestHelperParent$")
	cmd.Env = append(os.Environ(), "FWPREP_PARENT_HELPER=parent")
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	line, err := bufio.NewReader(out).ReadString('\n')
	if err != nil {
		cmd.Process.Kill()
		t.Fatalf("helper: %v", err)
	}
	child, err := strconv.Atoi(strings.TrimSpace(line))
	if err != nil {
		cmd.Process.Kill()
		t.Fatalf("helper said %q", line)
	}
	defer syscall.Kill(child, syscall.SIGKILL)
	if gone(child) {
		t.Fatal("the child ended before its parent")
	}
	cmd.Process.Kill()
	cmd.Wait()
	for deadline := time.Now().Add(10 * time.Second); !gone(child); {
		if time.Now().After(deadline) {
			t.Fatal("the child outlived its parent")
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// A parent that ended before the child asked to end with it: the child sees it.
func TestEndWithParentAlreadyGone(t *testing.T) {
	cmd := exec.Command(os.Args[0], "-test.run=^TestHelperParent$")
	cmd.Env = append(os.Environ(), "FWPREP_PARENT_HELPER=check", "FWPREP_PARENT=-1")
	got, err := cmd.CombinedOutput()
	if err == nil || !strings.Contains(string(got), "has ended") {
		t.Fatalf("check passed with a wrong parent: %v\n%s", err, got)
	}
}

// TestHelperParent: "parent" starts a child that ties itself to it and prints the child's
// pid; "child" ties itself and waits; "check" only ties itself.
func TestHelperParent(t *testing.T) {
	switch os.Getenv("FWPREP_PARENT_HELPER") {
	case "parent":
		child := exec.Command(os.Args[0], "-test.run=^TestHelperParent$")
		child.Env = append(os.Environ(), "FWPREP_PARENT_HELPER=child", "FWPREP_PARENT="+strconv.Itoa(os.Getpid()))
		ready, err := child.StdoutPipe()
		if err != nil {
			t.Fatal(err)
		}
		if err := child.Start(); err != nil {
			t.Fatal(err)
		}
		// Once the child has asked (its "ready"), its pid for the test.
		if line, _ := bufio.NewReader(ready).ReadString('\n'); !strings.HasPrefix(line, "ready") {
			t.Fatalf("child said %q", line)
		}
		fmt.Println(child.Process.Pid)
		time.Sleep(time.Minute)
	case "child":
		if err := endWithParent(); err != nil {
			t.Fatal(err)
		}
		fmt.Println("ready")
		time.Sleep(time.Minute)
	case "check":
		if err := endWithParent(); err != nil {
			t.Fatal(err)
		}
	default:
		t.Skip("helper")
	}
}
