// SPDX-License-Identifier: BSD-2-Clause-Patent
package main

import (
	"encoding/binary"
	"io"
	"net"
	"testing"
	"time"
)

func TestIPv4AndTCPChecksums(t *testing.T) {
	src := [4]byte{198, 18, 0, 1}
	dst := [4]byte{1, 1, 1, 1}
	pkt := buildIPv4TCPSegment(src, dst, 443, 51234, 1000, 2000, tcpSYN|tcpACK, 65535, []byte("hi"))
	ip := pkt[utunHdrSize : utunHdrSize+20]
	if ipv4Checksum(ip) != 0 {
		t.Fatalf("expected valid IPv4 header checksum (fold==0), got 0x%04x", ipv4Checksum(ip))
	}
	tcp := pkt[utunHdrSize+20:]
	if transportChecksum(src, dst, protoTCP, tcp) != 0 {
		t.Fatalf("expected valid TCP checksum (fold==0), got 0x%04x", transportChecksum(src, dst, protoTCP, tcp))
	}
	if binary.BigEndian.Uint16(tcp[0:2]) != 443 || binary.BigEndian.Uint16(tcp[2:4]) != 51234 {
		t.Fatalf("unexpected TCP ports")
	}
}

func TestSocks5ClientHandshake(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()

	done := make(chan error, 1)
	go func() {
		c, err := ln.Accept()
		if err != nil {
			done <- err
			return
		}
		defer c.Close()
		var g [3]byte
		if _, err := io.ReadFull(c, g[:]); err != nil {
			done <- err
			return
		}
		_, _ = c.Write([]byte{0x05, 0x00})
		var req [10]byte
		if _, err := io.ReadFull(c, req[:]); err != nil {
			done <- err
			return
		}
		// Reply succeeded with 127.0.0.1:8080
		_, _ = c.Write([]byte{0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0x1F, 0x90})
		var ping [4]byte
		_, _ = io.ReadFull(c, ping[:])
		_, _ = c.Write(ping[:])
		done <- nil
	}()

	conn, err := dialSocks5TCP(ln.Addr().String(), [4]byte{93, 184, 216, 34}, 80, 2*time.Second)
	if err != nil {
		t.Fatalf("dialSocks5TCP failed: %v", err)
	}
	defer conn.Close()
	_, _ = conn.Write([]byte("PING"))
	var pong [4]byte
	if _, err := io.ReadFull(conn, pong[:]); err != nil || string(pong[:]) != "PING" {
		t.Fatalf("expected PING echo, got %q err=%v", string(pong[:]), err)
	}
	if err := <-done; err != nil {
		t.Fatalf("mock socks5 server error: %v", err)
	}
}
