// SPDX-License-Identifier: BSD-2-Clause-Patent
package main

import (
	"bytes"
	"encoding/binary"
	"io"
	"net"
	"sync"
	"testing"
	"time"
)

type chanTunWriter struct {
	mu   sync.Mutex
	pkts chan []byte
}

func newChanTunWriter() *chanTunWriter {
	return &chanTunWriter{pkts: make(chan []byte, 64)}
}

func (c *chanTunWriter) Write(p []byte) (int, error) {
	cp := make([]byte, len(p))
	copy(cp, p)
	c.pkts <- cp
	return len(p), nil
}

func startMockSocks5(t *testing.T, handler func(dstIP [4]byte, dstPort uint16, conn net.Conn)) (string, func()) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go func(conn net.Conn) {
				defer conn.Close()
				var g [3]byte
				if _, err := io.ReadFull(conn, g[:]); err != nil {
					return
				}
				_, _ = conn.Write([]byte{0x05, 0x00})
				var req [10]byte
				if _, err := io.ReadFull(conn, req[:]); err != nil {
					return
				}
				var dstIP [4]byte
				copy(dstIP[:], req[4:8])
				dstPort := binary.BigEndian.Uint16(req[8:10])
				_, _ = conn.Write([]byte{0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0x1F, 0x90})
				handler(dstIP, dstPort, conn)
			}(c)
		}
	}()
	return ln.Addr().String(), func() { _ = ln.Close() }
}

func TestIPv4AndTCPAndUDPChecksums(t *testing.T) {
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

	udpPkt := buildIPv4UDPPacket(dst, src, 53, 53001, []byte("0123456789abcdef"))
	uip := udpPkt[utunHdrSize : utunHdrSize+20]
	if ipv4Checksum(uip) != 0 {
		t.Fatalf("expected valid UDP IPv4 checksum, got 0x%04x", ipv4Checksum(uip))
	}
	udp := udpPkt[utunHdrSize+20:]
	if transportChecksum(dst, src, protoUDP, udp) != 0 {
		t.Fatalf("expected valid UDP checksum, got 0x%04x", transportChecksum(dst, src, protoUDP, udp))
	}
}

func TestSocks5ClientHandshake(t *testing.T) {
	addr, stop := startMockSocks5(t, func(dstIP [4]byte, dstPort uint16, conn net.Conn) {
		var ping [4]byte
		if _, err := io.ReadFull(conn, ping[:]); err == nil {
			_, _ = conn.Write(ping[:])
		}
	})
	defer stop()

	conn, err := dialSocks5TCP(addr, [4]byte{93, 184, 216, 34}, 80, 2*time.Second)
	if err != nil {
		t.Fatalf("dialSocks5TCP failed: %v", err)
	}
	defer conn.Close()
	_, _ = conn.Write([]byte("PING"))
	var pong [4]byte
	if _, err := io.ReadFull(conn, pong[:]); err != nil || string(pong[:]) != "PING" {
		t.Fatalf("expected PING echo, got %q err=%v", string(pong[:]), err)
	}
}

func TestUDPDNSOverSocks5TCP(t *testing.T) {
	fakeDNSReply := []byte{
		0xAB, 0xCD, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x03, 'a', 'p', 'p', 0x00,
	}
	var gotTarget [4]byte
	var gotPort uint16
	addr, stop := startMockSocks5(t, func(dstIP [4]byte, dstPort uint16, conn net.Conn) {
		gotTarget = dstIP
		gotPort = dstPort
		var lbuf [2]byte
		if _, err := io.ReadFull(conn, lbuf[:]); err != nil {
			return
		}
		qlen := int(binary.BigEndian.Uint16(lbuf[:]))
		q := make([]byte, qlen)
		if _, err := io.ReadFull(conn, q); err != nil {
			return
		}
		out := make([]byte, 2+len(fakeDNSReply))
		binary.BigEndian.PutUint16(out[0:2], uint16(len(fakeDNSReply)))
		copy(out[2:], fakeDNSReply)
		_, _ = conn.Write(out)
	})
	defer stop()

	tw := newChanTunWriter()
	eng := newUtunEngine(tw, addr, "192.168.43.1")
	cliIP := [4]byte{198, 18, 0, 1}
	gwDNS := [4]byte{192, 168, 43, 1} // Private hotspot gateway -> must redirect to public DNS over SOCKS5!
	query := []byte{0xAB, 0xCD, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}
	eng.handlePacket(buildIPv4UDPPacket(cliIP, gwDNS, 55123, 53, query))

	select {
	case pkt := <-tw.pkts:
		ip := pkt[utunHdrSize : utunHdrSize+20]
		udp := pkt[utunHdrSize+20:]
		if !bytes.Equal(ip[12:16], gwDNS[:]) || !bytes.Equal(ip[16:20], cliIP[:]) {
			t.Fatalf("DNS reply IPs not mirrored properly")
		}
		if binary.BigEndian.Uint16(udp[0:2]) != 53 || binary.BigEndian.Uint16(udp[2:4]) != 55123 {
			t.Fatalf("DNS reply ports mismatch")
		}
		if !bytes.Equal(udp[8:], fakeDNSReply) {
			t.Fatalf("DNS payload mismatch")
		}
		if gotPort != 53 || gotTarget != ([4]byte{223, 5, 5, 5}) {
			t.Fatalf("expected private hotspot DNS to redirect to 223.5.5.5:53, got %v:%d", gotTarget, gotPort)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for DNS UDP reply")
	}
}

func TestTCPHalfCloseAndNoSpuriousRST(t *testing.T) {
	addr, stop := startMockSocks5(t, func(dstIP [4]byte, dstPort uint16, conn net.Conn) {
		// Read until client half-closes (EOF), THEN send response and close!
		req, err := io.ReadAll(conn)
		if err != nil {
			return
		}
		_, _ = conn.Write(append([]byte("ECHO:"), req...))
	})
	defer stop()

	tw := newChanTunWriter()
	eng := newUtunEngine(tw, addr, "192.168.43.1")
	cliIP := [4]byte{198, 18, 0, 1}
	srvIP := [4]byte{93, 184, 216, 34}
	cliSeq := uint32(1000)

	// 1. Client SYN (with MSS=1360, WScale=4)
	synOpts := []byte{0x02, 0x04, 0x05, 0x50, 0x03, 0x03, 0x04, 0x01}
	eng.handlePacket(buildIPv4TCPSegmentWithOpts(cliIP, srvIP, 40000, 80, cliSeq, 0, tcpSYN, 65535, synOpts, nil))
	cliSeq++

	// Expect SYN|ACK
	var srvSeq uint32
	select {
	case pkt := <-tw.pkts:
		tcp := pkt[utunHdrSize+20:]
		if tcp[13]&(tcpSYN|tcpACK) != (tcpSYN | tcpACK) {
			t.Fatalf("expected SYN|ACK, got flags=0x%02x", tcp[13])
		}
		srvSeq = binary.BigEndian.Uint32(tcp[4:8]) + 1
	case <-time.After(2 * time.Second):
		t.Fatal("timeout waiting for SYN|ACK")
	}

	// 2. Client ACK + payload + FIN (half-close!)
	payload := []byte("HELLO")
	eng.handlePacket(buildIPv4TCPSegment(cliIP, srvIP, 40000, 80, cliSeq, srvSeq, tcpPSH|tcpACK|tcpFIN, 65535, payload))
	cliSeq += uint32(len(payload)) + 1

	// Collect packets until we receive ECHO:HELLO and server FIN|ACK, asserting ZERO RSTs!
	var received []byte
	gotFin := false
	deadline := time.After(3 * time.Second)
	for !gotFin {
		select {
		case pkt := <-tw.pkts:
			tcp := pkt[utunHdrSize+20:]
			doff := int(tcp[12]>>4) * 4
			flags := tcp[13]
			if (flags & tcpRST) != 0 {
				t.Fatalf("received unexpected spurious RST during clean half-close!")
			}
			data := tcp[doff:]
			if len(data) > 0 {
				received = append(received, data...)
				srvSeq += uint32(len(data))
				eng.handlePacket(buildIPv4TCPSegment(cliIP, srvIP, 40000, 80, cliSeq, srvSeq, tcpACK, 65535, nil))
			}
			if (flags & tcpFIN) != 0 {
				srvSeq++
				gotFin = true
				// Send final client ACK -> must NOT trigger spurious RST!
				eng.handlePacket(buildIPv4TCPSegment(cliIP, srvIP, 40000, 80, cliSeq, srvSeq, tcpACK, 65535, nil))
			}
		case <-deadline:
			t.Fatalf("timed out waiting for half-close response (got=%q)", string(received))
		}
	}

	if string(received) != "ECHO:HELLO" {
		t.Fatalf("expected ECHO:HELLO after client half-close, got %q", string(received))
	}
	// Ensure no spurious RST arrives after final ACK.
	select {
	case pkt := <-tw.pkts:
		tcp := pkt[utunHdrSize+20:]
		if (tcp[13] & tcpRST) != 0 {
			t.Fatalf("received spurious RST after final ACK!")
		}
	case <-time.After(150 * time.Millisecond):
	}
}
