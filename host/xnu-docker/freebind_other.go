//go:build !linux

package main

import (
	"errors"
	"syscall"
)

func freebind(_, _ string, _ syscall.RawConn) error { return errors.New("the host side is Linux's") }
