// SPDX-License-Identifier: MIT
package main

import (
	"testing"
)

func TestDeviceEvidenceRejectsWrongOrMissingIdentity(t *testing.T) {
	c := Config{Models: []string{"SM-G980F"}, Bootloaders: []string{"G980FXXSNHYB7"}, Products: []string{"x1s", "x1slte"}}
	base := []string{"SM-G980F", "G980FXXSNHYB7", "x1s", "exynos990", "0", "unlocked"}
	check := func(v []string) error { return verifyIdentity(c, v[0], v[1], v[2], v[3], v[4], v[5]) }
	if e := check(base); e != nil {
		t.Fatal(e)
	}
	for i := range base {
		v := append([]string(nil), base...)
		v[i] = "wrong"
		if e := check(v); e == nil {
			t.Fatal("bad identity evidence accepted", i)
		}
	}
	v := append([]string(nil), base...)
	v[4] = ""
	v[5] = ""
	if e := check(v); e == nil {
		t.Fatal("missing unlock evidence accepted")
	}
	v[4] = "1"
	v[5] = "unlocked"
	if e := check(v); e == nil {
		t.Fatal("conflicting unlock evidence accepted")
	}
}
func TestMountEvidenceIsParsedAndMissingEvidenceFails(t *testing.T) {
	mounted, e := mountedDevices("27 1 8:21 / /data rw,nosuid - ext4 /dev/block/sda21 rw\n28 1 253:0 / /system_root ro - ext4 /dev/block/dm-0 ro\n")
	if e != nil || !mounted["8:21"] || !mounted["253:0"] || mounted["8:1"] {
		t.Fatal(mounted, e)
	}
	for _, bad := range []string{"", "truncated", "27 1 bad / /data rw - ext4 /dev/block/sda21 rw", "27 1 8:999999999999999 / /data rw - ext4 /dev/block/sda21 rw"} {
		if _, e := mountedDevices(bad); e == nil {
			t.Fatal("missing/malformed mount evidence accepted")
		}
	}
}

func TestUntrustedErrorTextCannotInjectRecoveryCommands(t *testing.T) {
	if got := uiText("bad.zip\nwipe_cache\rreboot\x00"); got != "bad.zip wipe_cache reboot " {
		t.Fatal(got)
	}
}

func TestSamsungBootloaderPropertiesTakePrecedenceOverGenericRecoveryTemplate(t *testing.T) {
	c := Config{Models: []string{"SM-G980F"}, Bootloaders: []string{"G980FXXSNHYB7"}, Products: []string{"x1s", "x1slte"}}
	values := map[string]string{"ro.boot.em.model": "SM-G980F", "ro.product.model": "SM-G981B", "ro.bootloader": "G980FXXSNHYB7", "ro.product.device": "x1s", "ro.board.platform": "exynos990", "ro.boot.flash.locked": "0", "ro.boot.vbmeta.device_state": "unlocked"}
	get := func(key string) string { return values[key] }
	if e := verifyRecoveryIdentity(c, get); e != nil {
		t.Fatal(e)
	}
	values["ro.boot.em.model"] = "SM-G981B"
	values["ro.product.model"] = "SM-G980F"
	if e := verifyRecoveryIdentity(c, get); e == nil {
		t.Fatal("wrong hardware model accepted despite product template")
	}
	delete(values, "ro.boot.em.model")
	values["ro.boot.bootloader"] = "different"
	if e := verifyRecoveryIdentity(c, get); e == nil {
		t.Fatal("conflicting bootloaders accepted")
	}
	delete(values, "ro.bootloader")
	values["ro.boot.bootloader"] = "G980FXXSNHYB7"
	if e := verifyRecoveryIdentity(c, get); e != nil {
		t.Fatal("qualified fallback rejected", e)
	}
}

func TestUnifiedExynos990TWRPProductAcceptedOnlyWithExactIdentity(t *testing.T) {
	c := Config{Models: []string{"SM-G980F"}, Bootloaders: []string{"G980FXXSNHYB7"}, Products: []string{"x1s", "x1slte"}}
	if e := verifyIdentity(c, "SM-G980F", "G980FXXSNHYB7", "z3s", "exynos990", "0", "unlocked"); e != nil {
		t.Fatal("unified TWRP on the exact S20 refused:", e)
	}
	if e := verifyIdentity(c, "SM-G988B", "G980FXXSNHYB7", "z3s", "exynos990", "0", "unlocked"); e == nil {
		t.Fatal("unified TWRP on another model accepted")
	}
	if e := verifyIdentity(c, "SM-G980F", "G980FXXSNHYB7", "a52q", "exynos990", "0", "unlocked"); e == nil {
		t.Fatal("non-Exynos-990 product accepted")
	}
}

func TestRegionalFirmwareIdentity(t *testing.T) {
	c := Config{AllowWrites: true, Models: []string{"SM-G986B"}, Bootloaders: []string{"G986BXXSNHYB1"}, Products: []string{"y2s"}}
	for _, tc := range []struct {
		model, firmware, soc string
		accepted             bool
	}{
		{"SM-G986B", "g986b-lab", "exynos990", true},
		{"SM-G986B/DS", "G986BXXU1ABCD", "exynos990", true},
		{"SM-G986N", "G986NKSU1ABCD", "exynos9830", true},
		{"SM-G986N", "G986BXXU1ABCD", "exynos990", false},
		{"SM-G985F", "G985FXXU1ABCD", "exynos990", true}, // sibling: accepted, warned (siblingOnly)
		{"SM-G986U", "G986USQU1ABCD", "kona", false},
	} {
		err := verifyIdentity(c, tc.model, tc.firmware, "y2s", tc.soc, "0", "unlocked")
		if (err == nil) != tc.accepted {
			t.Errorf("%v: %v", tc, err)
		}
	}
}

func TestSiblingModelsAccepted(t *testing.T) {
	// One package per board: the measured model and its LTE/5G sibling are both accepted.
	for _, pair := range [][3]string{
		{"SM-G980F", "SM-G981B", "G981BXXU1ABCD"}, {"SM-G981B", "SM-G980F", "G980FXXU1ABCD"},
		{"SM-G986B", "SM-G985F", "G985FXXU1ABCD"}, {"SM-G985F", "SM-G986B", "G986BXXU1ABCD"},
	} {
		c := Config{Models: []string{pair[0]}, Products: []string{"y2s"}}
		for _, writes := range []bool{false, true} {
			c.AllowWrites = writes
			if err := verifyIdentity(c, pair[1], pair[2], "y2s", "exynos990", "0", "unlocked"); err != nil {
				t.Fatalf("model=%s writes=%v err=%v", pair[1], writes, err)
			}
		}
		if !siblingOnly(c, pair[1]) || !siblingOnly(c, pair[1]+"/DS") {
			t.Fatalf("%s must be sibling-only in a %s package", pair[1], pair[0])
		}
		if siblingOnly(c, pair[0]) {
			t.Fatalf("%s is the measured model, not a sibling", pair[0])
		}
	}
	// Not siblings: other boards, and the regional variant of the measured model itself.
	c := Config{Models: []string{"SM-G980F"}}
	for _, m := range []string{"SM-G986B", "SM-G988B", "SM-G980N", "SM-G980F"} {
		if siblingOnly(c, m) {
			t.Fatalf("%s must not be treated as an S20 sibling", m)
		}
	}
}

func TestS20UltraIdentity(t *testing.T) {
	c := Config{AllowWrites: true, Models: []string{"SM-G988B"}, Bootloaders: []string{"G988BXXSNHYB1"}, Products: []string{"z3s"}}
	for _, tc := range []struct {
		model, firmware string
		ok              bool
	}{
		{"SM-G988B", "G988BXXSNHYB1", true},
		{"SM-G988B", "G988BXXUEFVG5", true}, // other bootloader of the same model
		{"SM-G988B/DS", "G988BXXSKHXEA", true},
		{"SM-G986B", "G986BXXSNHYB1", false}, // the S20+ is not an S20 Ultra
		{"SM-G980F", "G980FXXSNHYB7", false},
	} {
		if err := verifyIdentity(c, tc.model, tc.firmware, "z3s", "exynos990", "0", "unlocked"); (err == nil) != tc.ok {
			t.Errorf("%+v: %v", tc, err)
		}
		if siblingOnly(c, tc.model) {
			t.Errorf("%s has no sibling in an S20 Ultra package", tc.model)
		}
	}
	if !y2sFamily("z3s") || !y2sFamily("y2s") || !y2sFamily("c2s") || y2sFamily("x1slte") {
		t.Fatal("y2sFamily")
	}
}
