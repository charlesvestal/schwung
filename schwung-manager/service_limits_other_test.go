//go:build !linux

package main

import "testing"

func TestServiceLimitsAppliedOnLinux(t *testing.T) {
	t.Skip("service limits are Linux calls; checked in CI")
}
