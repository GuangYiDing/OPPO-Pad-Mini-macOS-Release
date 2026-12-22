// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-tun2socks — Zero-dependency macOS utun IPv4 TCP/DNS-over-SOCKS5 transparent forwarder (docs/38 PL3.1).
// Opened and supervised by `opd-linkd`: configures a dedicated utun interface with split default
// routes (0.0.0.0/1 + 128.0.0.0/1) and a host bypass route for the phone gateway so CLI tools
// and non-proxy-aware apps transparently route over Android LocalOnlyHotspot SOCKS5.

package main

import (
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

const (
	afSystem         = 32
	afSysControl     = 2
	sysprotoControl  = 2
	utunControlName  = "com.apple.net.utun_control"
	ctlIOCGInfo      = 0xc0644e03
	utunOptIfname    = 2
	utunHdrSize      = 4
	protoTCP         = 6
	protoUDP         = 17
	tcpFIN           = 0x01
	tcpSYN           = 0x02
	tcpRST           = 0x04
	tcpPSH           = 0x08
	tcpACK           = 0x10
	defaultMTU       = 1400
	defaultMSS       = 1360
	tunLocalIP       = "198.18.0.1"
	tunPeerIP        = "198.18.0.2"
)

type ctlInfo struct {
	ctlID   uint32
	ctlName [96]byte
}

type sockaddrCtl struct {
	scLen      uint8
	scFamily   uint8
	ssSysaddr  uint16
	scID       uint32
	scUnit     uint32
	scReserved [5]uint32
}

func openUtun() (*os.File, string, error) {
	fd, err := syscall.Socket(afSystem, syscall.SOCK_DGRAM, sysprotoControl)
	if err != nil {
		return nil, "", fmt.Errorf("socket(AF_SYSTEM): %w", err)
	}
	var info ctlInfo
	copy(info.ctlName[:], utunControlName)
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), uintptr(ctlIOCGInfo), uintptr(unsafe.Pointer(&info)))
	if errno != 0 {
		syscall.Close(fd)
		return nil, "", fmt.Errorf("ioctl(CTLIOCGINFO): %w", errno)
	}
	sa := sockaddrCtl{
		scLen:     uint8(unsafe.Sizeof(sockaddrCtl{})),
		scFamily:  afSystem,
		ssSysaddr: afSysControl,
		scID:      info.ctlID,
		scUnit:    0, // auto-assign next free utunN
	}
	_, _, errno = syscall.Syscall(syscall.SYS_CONNECT, uintptr(fd), uintptr(unsafe.Pointer(&sa)), uintptr(sa.scLen))
	if errno != 0 {
		syscall.Close(fd)
		return nil, "", fmt.Errorf("connect(utun): %w", errno)
	}
	var ifname [32]byte
	ifnameLen := uint32(len(ifname))
	_, _, errno = syscall.Syscall6(
		syscall.SYS_GETSOCKOPT,
		uintptr(fd),
		uintptr(sysprotoControl),
		uintptr(utunOptIfname),
		uintptr(unsafe.Pointer(&ifname[0])),
		uintptr(unsafe.Pointer(&ifnameLen)),
		0,
	)
	if errno != 0 {
		syscall.Close(fd)
		return nil, "", fmt.Errorf("getsockopt(UTUN_OPT_IFNAME): %w", errno)
	}
	name := string(ifname[:ifnameLen])
	for i := 0; i < len(name); i++ {
		if name[i] == 0 {
			name = name[:i]
			break
		}
	}
	return os.NewFile(uintptr(fd), name), name, nil
}

func configureRoutes(ifname, gw, bypassIf string) error {
	cmds := [][]string{
		{"/sbin/ifconfig", ifname, "inet", tunLocalIP, tunPeerIP, "netmask", "255.255.255.0", "mtu", fmt.Sprintf("%d", defaultMTU), "up"},
		{"/sbin/route", "-n", "add", "-host", gw, "-interface", bypassIf},
		{"/sbin/route", "-n", "add", "-net", "0.0.0.0/1", "-interface", ifname},
		{"/sbin/route", "-n", "add", "-net", "128.0.0.0/1", "-interface", ifname},
	}
	for _, c := range cmds {
		if out, err := exec.Command(c[0], c[1:]...).CombinedOutput(); err != nil {
			// Ignore "File exists" on host route
			if c[1] == "-n" && c[2] == "add" && c[3] == "-host" {
				continue
			}
			cleanupRoutes(gw)
			return fmt.Errorf("%v failed: %w (%s)", c, err, string(out))
		}
	}
	return nil
}

func cleanupRoutes(gw string) {
	_ = exec.Command("/sbin/route", "-n", "delete", "-net", "0.0.0.0/1").Run()
	_ = exec.Command("/sbin/route", "-n", "delete", "-net", "128.0.0.0/1").Run()
	if gw != "" {
		_ = exec.Command("/sbin/route", "-n", "delete", "-host", gw).Run()
	}
}

// MARK: - RFC 1071 IPv4 / TCP / UDP Checksums

func onesComplementSum(data []byte) uint32 {
	var sum uint32
	n := len(data)
	for i := 0; i+1 < n; i += 2 {
		sum += uint32(binary.BigEndian.Uint16(data[i : i+2]))
	}
	if n%2 == 1 {
		sum += uint32(data[n-1]) << 8
	}
	return sum
}

func foldChecksum(sum uint32) uint16 {
	for sum > 0xFFFF {
		sum = (sum & 0xFFFF) + (sum >> 16)
	}
	return ^uint16(sum)
}

func ipv4Checksum(hdr []byte) uint16 {
	return foldChecksum(onesComplementSum(hdr))
}

func transportChecksum(srcIP, dstIP [4]byte, proto uint8, seg []byte) uint16 {
	var pseudo [12]byte
	copy(pseudo[0:4], srcIP[:])
	copy(pseudo[4:8], dstIP[:])
	pseudo[8] = 0
	pseudo[9] = proto
	binary.BigEndian.PutUint16(pseudo[10:12], uint16(len(seg)))
	return foldChecksum(onesComplementSum(pseudo[:]) + onesComplementSum(seg))
}

// MARK: - Minimal SOCKS5 Client (RFC 1928 No-Auth CONNECT)

func dialSocks5TCP(socksAddr string, dstIP [4]byte, dstPort uint16, timeout time.Duration) (net.Conn, error) {
	conn, err := net.DialTimeout("tcp", socksAddr, timeout)
	if err != nil {
		return nil, err
	}
	_ = conn.SetDeadline(time.Now().Add(timeout))
	// Greeting: VER=5, NMETHODS=1, METHOD=0 (no auth)
	if _, err := conn.Write([]byte{0x05, 0x01, 0x00}); err != nil {
		conn.Close()
		return nil, err
	}
	var greetResp [2]byte
	if _, err := io.ReadFull(conn, greetResp[:]); err != nil {
		conn.Close()
		return nil, err
	}
	if greetResp[0] != 0x05 || greetResp[1] != 0x00 {
		conn.Close()
		return nil, errors.New("socks5 auth rejected")
	}
	// CONNECT IPv4 request
	req := []byte{
		0x05, 0x01, 0x00, 0x01,
		dstIP[0], dstIP[1], dstIP[2], dstIP[3],
		byte(dstPort >> 8), byte(dstPort & 0xFF),
	}
	if _, err := conn.Write(req); err != nil {
		conn.Close()
		return nil, err
	}
	var hdr [4]byte
	if _, err := io.ReadFull(conn, hdr[:]); err != nil {
		conn.Close()
		return nil, err
	}
	if hdr[0] != 0x05 || hdr[1] != 0x00 {
		conn.Close()
		return nil, fmt.Errorf("socks5 connect failed rep=0x%02x", hdr[1])
	}
	// Drain bound address
	switch hdr[3] {
	case 0x01:
		var skip [6]byte
		_, _ = io.ReadFull(conn, skip[:])
	case 0x03:
		var l [1]byte
		_, _ = io.ReadFull(conn, l[:])
		skip := make([]byte, int(l[0])+2)
		_, _ = io.ReadFull(conn, skip)
	case 0x04:
		var skip [18]byte
		_, _ = io.ReadFull(conn, skip[:])
	}
	_ = conn.SetDeadline(time.Time{})
	return conn, nil
}

// MARK: - Userspace TCP Stream Forwarder over utun

type flowKey struct {
	srcIP   [4]byte
	dstIP   [4]byte
	srcPort uint16
	dstPort uint16
}

type tcpSession struct {
	key        flowKey
	socksConn  net.Conn
	mu         sync.Mutex
	srvSeq     uint32
	cliNextSeq uint32
	closed     bool
}

type utunEngine struct {
	tunFile   *os.File
	socksAddr string
	writeMu   sync.Mutex
	sessMu    sync.Mutex
	sessions  map[flowKey]*tcpSession
}

func newUtunEngine(tunFile *os.File, socksAddr string) *utunEngine {
	return &utunEngine{
		tunFile:   tunFile,
		socksAddr: socksAddr,
		sessions:  make(map[flowKey]*tcpSession),
	}
}

func buildIPv4TCPSegment(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, window uint16, payload []byte) []byte {
	totalLen := 20 + 20 + len(payload)
	pkt := make([]byte, utunHdrSize+totalLen)
	binary.BigEndian.PutUint32(pkt[0:4], syscall.AF_INET)

	ip := pkt[utunHdrSize : utunHdrSize+20]
	ip[0] = 0x45
	binary.BigEndian.PutUint16(ip[2:4], uint16(totalLen))
	ip[6] = 0x40 // DF
	ip[8] = 64   // TTL
	ip[9] = protoTCP
	copy(ip[12:16], srcIP[:])
	copy(ip[16:20], dstIP[:])
	binary.BigEndian.PutUint16(ip[10:12], ipv4Checksum(ip))

	tcp := pkt[utunHdrSize+20:]
	binary.BigEndian.PutUint16(tcp[0:2], srcPort)
	binary.BigEndian.PutUint16(tcp[2:4], dstPort)
	binary.BigEndian.PutUint32(tcp[4:8], seq)
	binary.BigEndian.PutUint32(tcp[8:12], ack)
	tcp[12] = 5 << 4
	tcp[13] = flags
	binary.BigEndian.PutUint16(tcp[14:16], window)
	copy(tcp[20:], payload)
	binary.BigEndian.PutUint16(tcp[16:18], transportChecksum(srcIP, dstIP, protoTCP, tcp))
	return pkt
}

func (e *utunEngine) sendTCP(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, payload []byte) {
	pkt := buildIPv4TCPSegment(srcIP, dstIP, srcPort, dstPort, seq, ack, flags, 65535, payload)
	e.writeMu.Lock()
	_, _ = e.tunFile.Write(pkt)
	e.writeMu.Unlock()
}

func (e *utunEngine) handlePacket(pkt []byte) {
	if len(pkt) < utunHdrSize+20 {
		return
	}
	af := binary.BigEndian.Uint32(pkt[0:4])
	if af != syscall.AF_INET {
		return
	}
	ip := pkt[utunHdrSize:]
	if ip[0]>>4 != 4 {
		return
	}
	ihl := int(ip[0]&0x0F) * 4
	if ihl < 20 || len(ip) < ihl {
		return
	}
	totalLen := int(binary.BigEndian.Uint16(ip[2:4]))
	if totalLen > len(ip) || totalLen < ihl {
		return
	}
	proto := ip[9]
	var srcIP, dstIP [4]byte
	copy(srcIP[:], ip[12:16])
	copy(dstIP[:], ip[16:20])
	l4 := ip[ihl:totalLen]

	if proto == protoTCP && len(l4) >= 20 {
		e.handleTCP(srcIP, dstIP, l4)
	}
}

func (e *utunEngine) handleTCP(srcIP, dstIP [4]byte, tcp []byte) {
	srcPort := binary.BigEndian.Uint16(tcp[0:2])
	dstPort := binary.BigEndian.Uint16(tcp[2:4])
	seq := binary.BigEndian.Uint32(tcp[4:8])
	doff := int(tcp[12]>>4) * 4
	if doff < 20 || doff > len(tcp) {
		return
	}
	flags := tcp[13]
	payload := tcp[doff:]
	key := flowKey{srcIP: srcIP, dstIP: dstIP, srcPort: srcPort, dstPort: dstPort}

	if (flags&tcpSYN) != 0 && (flags&tcpACK) == 0 {
		e.sessMu.Lock()
		if _, exists := e.sessions[key]; exists {
			e.sessMu.Unlock()
			return
		}
		sess := &tcpSession{
			key:        key,
			srvSeq:     uint32(time.Now().UnixNano() & 0x7FFFFFFF),
			cliNextSeq: seq + 1,
		}
		e.sessions[key] = sess
		e.sessMu.Unlock()

		go e.openAndPump(sess)
		return
	}

	e.sessMu.Lock()
	sess := e.sessions[key]
	e.sessMu.Unlock()
	if sess == nil {
		if (flags & tcpRST) == 0 {
			e.sendTCP(dstIP, srcIP, dstPort, srcPort, 0, seq+1, tcpRST|tcpACK, nil)
		}
		return
	}

	if (flags & tcpRST) != 0 {
		e.closeSession(sess, false)
		return
	}

	sess.mu.Lock()
	if sess.closed {
		sess.mu.Unlock()
		return
	}
	if len(payload) > 0 && seq == sess.cliNextSeq {
		sess.cliNextSeq += uint32(len(payload))
		ackNum := sess.cliNextSeq
		srvSeq := sess.srvSeq
		conn := sess.socksConn
		sess.mu.Unlock()
		if conn != nil {
			if _, err := conn.Write(payload); err != nil {
				e.closeSession(sess, true)
				return
			}
		}
		e.sendTCP(dstIP, srcIP, dstPort, srcPort, srvSeq, ackNum, tcpACK, nil)
	} else {
		sess.mu.Unlock()
	}

	if (flags & tcpFIN) != 0 {
		sess.mu.Lock()
		sess.cliNextSeq++
		ackNum := sess.cliNextSeq
		srvSeq := sess.srvSeq
		sess.mu.Unlock()
		e.sendTCP(dstIP, srcIP, dstPort, srcPort, srvSeq, ackNum, tcpFIN|tcpACK, nil)
		e.closeSession(sess, false)
	}
}

func (e *utunEngine) openAndPump(sess *tcpSession) {
	conn, err := dialSocks5TCP(e.socksAddr, sess.key.dstIP, sess.key.dstPort, 6*time.Second)
	if err != nil {
		e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, 0, sess.cliNextSeq, tcpRST|tcpACK, nil)
		e.closeSession(sess, false)
		return
	}
	sess.mu.Lock()
	if sess.closed {
		sess.mu.Unlock()
		conn.Close()
		return
	}
	sess.socksConn = conn
	synSeq := sess.srvSeq
	sess.srvSeq++
	ackNum := sess.cliNextSeq
	sess.mu.Unlock()

	e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, synSeq, ackNum, tcpSYN|tcpACK, nil)

	buf := make([]byte, defaultMSS)
	for {
		n, rerr := conn.Read(buf)
		if n > 0 {
			sess.mu.Lock()
			if sess.closed {
				sess.mu.Unlock()
				return
			}
			seq := sess.srvSeq
			sess.srvSeq += uint32(n)
			ack := sess.cliNextSeq
			sess.mu.Unlock()
			e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, seq, ack, tcpPSH|tcpACK, buf[:n])
		}
		if rerr != nil {
			sess.mu.Lock()
			seq := sess.srvSeq
			sess.srvSeq++
			ack := sess.cliNextSeq
			sess.mu.Unlock()
			e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, seq, ack, tcpFIN|tcpACK, nil)
			e.closeSession(sess, false)
			return
		}
	}
}

func (e *utunEngine) closeSession(sess *tcpSession, sendRst bool) {
	e.sessMu.Lock()
	delete(e.sessions, sess.key)
	e.sessMu.Unlock()

	sess.mu.Lock()
	if sess.closed {
		sess.mu.Unlock()
		return
	}
	sess.closed = true
	conn := sess.socksConn
	seq := sess.srvSeq
	ack := sess.cliNextSeq
	sess.mu.Unlock()

	if conn != nil {
		conn.Close()
	}
	if sendRst {
		e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, seq, ack, tcpRST|tcpACK, nil)
	}
}

func main() {
	socksAddr := flag.String("socks", "", "SOCKS5 proxy address (host:port)")
	gw := flag.String("gw", "", "Phone hotspot gateway IPv4 for bypass route")
	bypassIf := flag.String("bypass-if", "en0", "Wi-Fi interface name for bypass route")
	flag.Parse()

	if *socksAddr == "" || *gw == "" {
		fmt.Fprintln(os.Stderr, "usage: opd-tun2socks --socks <host:port> --gw <ipv4> [--bypass-if en0]")
		os.Exit(2)
	}

	tunFile, ifname, err := openUtun()
	if err != nil {
		fmt.Fprintf(os.Stderr, "openUtun failed: %v\n", err)
		os.Exit(1)
	}
	defer tunFile.Close()

	if err := configureRoutes(ifname, *gw, *bypassIf); err != nil {
		fmt.Fprintf(os.Stderr, "configureRoutes failed: %v\n", err)
		os.Exit(1)
	}
	defer cleanupRoutes(*gw)

	sigCh := make(chan os.Signal, 2)
	signal.Notify(sigCh, syscall.SIGTERM, syscall.SIGINT)
	go func() {
		<-sigCh
		cleanupRoutes(*gw)
		tunFile.Close()
		os.Exit(0)
	}()

	fmt.Printf("READY %s\n", ifname)
	_ = os.Stdout.Sync()

	eng := newUtunEngine(tunFile, *socksAddr)
	buf := make([]byte, 4096)
	for {
		n, err := tunFile.Read(buf)
		if err != nil {
			break
		}
		if n > 0 {
			pktCopy := make([]byte, n)
			copy(pktCopy, buf[:n])
			eng.handlePacket(pktCopy)
		}
	}
}
