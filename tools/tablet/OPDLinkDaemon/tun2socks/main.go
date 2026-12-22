// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-tun2socks — Zero-dependency macOS utun IPv4 TCP + UDP-DNS-over-SOCKS5 transparent forwarder (docs/38 PL3.1).
// Opened and supervised by `opd-linkd`: configures a dedicated utun interface with split default
// routes (0.0.0.0/1 + 128.0.0.0/1) and a host bypass route for the phone gateway so CLI tools
// and non-proxy-aware apps transparently route TCP and DNS over Android LocalOnlyHotspot SOCKS5.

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
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

const (
	afSystem        = 32
	afSysControl    = 2
	sysprotoControl = 2
	utunControlName = "com.apple.net.utun_control"
	ctlIOCGInfo     = 0xc0644e03
	utunOptIfname   = 2
	utunHdrSize     = 4
	protoTCP        = 6
	protoUDP        = 17
	tcpFIN          = 0x01
	tcpSYN          = 0x02
	tcpRST          = 0x04
	tcpPSH          = 0x08
	tcpACK          = 0x10
	defaultMTU      = 1400
	defaultMSS      = 1360
	tunLocalIP      = "198.18.0.1"
	tunPeerIP       = "198.18.0.2"

	maxInFlightBytes = 256 * 1024
	rtoInitial       = 350 * time.Millisecond
	maxRetransmits   = 6
	timeWaitLinger   = 2 * time.Second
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
			outStr := strings.ToLower(string(out))
			// Only ignore genuine "File exists" on the bypass host route.
			if c[1] == "-n" && c[2] == "add" && c[3] == "-host" && strings.Contains(outStr, "file exists") {
				continue
			}
			cleanupRoutes(gw)
			return fmt.Errorf("%v failed: %w (%s)", c, err, strings.TrimSpace(string(out)))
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

func seqBefore(a, b uint32) bool {
	return int32(a-b) < 0
}

func seqBeforeOrEq(a, b uint32) bool {
	return int32(a-b) <= 0
}

func isPrivateIPv4(ip [4]byte) bool {
	if ip[0] == 10 || ip[0] == 127 {
		return true
	}
	if ip[0] == 192 && ip[1] == 168 {
		return true
	}
	if ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31 {
		return true
	}
	if ip[0] == 169 && ip[1] == 254 {
		return true
	}
	if ip[0] == 198 && (ip[1] == 18 || ip[1] == 19) {
		return true
	}
	return false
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

// MARK: - Packet Builders

func buildIPv4TCPSegmentWithOpts(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, window uint16, opts []byte, payload []byte) []byte {
	optPad := len(opts)
	if optPad%4 != 0 {
		optPad += 4 - (optPad % 4)
	}
	tcpHdrLen := 20 + optPad
	totalLen := 20 + tcpHdrLen + len(payload)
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
	tcp[12] = uint8((tcpHdrLen / 4) << 4)
	tcp[13] = flags
	binary.BigEndian.PutUint16(tcp[14:16], window)
	copy(tcp[20:20+len(opts)], opts)
	copy(tcp[tcpHdrLen:], payload)
	binary.BigEndian.PutUint16(tcp[16:18], transportChecksum(srcIP, dstIP, protoTCP, tcp))
	return pkt
}

func buildIPv4TCPSegment(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, window uint16, payload []byte) []byte {
	return buildIPv4TCPSegmentWithOpts(srcIP, dstIP, srcPort, dstPort, seq, ack, flags, window, nil, payload)
}

func buildIPv4UDPPacket(srcIP, dstIP [4]byte, srcPort, dstPort uint16, payload []byte) []byte {
	udpLen := 8 + len(payload)
	totalLen := 20 + udpLen
	pkt := make([]byte, utunHdrSize+totalLen)
	binary.BigEndian.PutUint32(pkt[0:4], syscall.AF_INET)

	ip := pkt[utunHdrSize : utunHdrSize+20]
	ip[0] = 0x45
	binary.BigEndian.PutUint16(ip[2:4], uint16(totalLen))
	ip[6] = 0x40
	ip[8] = 64
	ip[9] = protoUDP
	copy(ip[12:16], srcIP[:])
	copy(ip[16:20], dstIP[:])
	binary.BigEndian.PutUint16(ip[10:12], ipv4Checksum(ip))

	udp := pkt[utunHdrSize+20:]
	binary.BigEndian.PutUint16(udp[0:2], srcPort)
	binary.BigEndian.PutUint16(udp[2:4], dstPort)
	binary.BigEndian.PutUint16(udp[4:6], uint16(udpLen))
	copy(udp[8:], payload)
	csum := transportChecksum(srcIP, dstIP, protoUDP, udp)
	if csum == 0 {
		csum = 0xFFFF
	}
	binary.BigEndian.PutUint16(udp[6:8], csum)
	return pkt
}

func parseTCPSynOptions(opts []byte) (mss uint16, wscale uint8) {
	mss = defaultMSS
	i := 0
	for i < len(opts) {
		kind := opts[i]
		if kind == 0 {
			break
		}
		if kind == 1 {
			i++
			continue
		}
		if i+1 >= len(opts) {
			break
		}
		l := int(opts[i+1])
		if l < 2 || i+l > len(opts) {
			break
		}
		if kind == 2 && l == 4 {
			v := binary.BigEndian.Uint16(opts[i+2 : i+4])
			if v >= 536 && v < mss {
				mss = v
			}
		} else if kind == 3 && l == 3 {
			ws := opts[i+2]
			if ws > 14 {
				ws = 14
			}
			wscale = ws
		}
		i += l
	}
	return mss, wscale
}

// MARK: - Userspace TCP + UDP-DNS Forwarder over utun

type flowKey struct {
	srcIP   [4]byte
	dstIP   [4]byte
	srcPort uint16
	dstPort uint16
}

type sentSegment struct {
	seq     uint32
	endSeq  uint32
	flags   uint8
	opts    []byte
	payload []byte
	sentAt  time.Time
	retries int
}

type tcpSession struct {
	key         flowKey
	socksConn   net.Conn
	mu          sync.Mutex
	cond        *sync.Cond
	srvSeq      uint32
	sndUna      uint32
	cliNextSeq  uint32
	cliRwnd     uint32
	cliWscale   uint8
	mss         uint16
	dupAckCount int
	lastAck     uint32
	unacked     []sentSegment
	cliFinRecvd bool
	srvFinSent  bool
	timeWait    bool
	closed      bool
	upCh        chan []byte
	upFinCh     chan struct{}
	upFinOnce   sync.Once
	doneCh      chan struct{}
	doneOnce    sync.Once
}

type utunEngine struct {
	tunWriter io.Writer
	socksAddr string
	gwIP      [4]byte
	hasGwIP   bool
	dnsSem    chan struct{}
	writeMu   sync.Mutex
	sessMu    sync.Mutex
	sessions  map[flowKey]*tcpSession
}

func newUtunEngine(tunWriter io.Writer, socksAddr string, gw string) *utunEngine {
	eng := &utunEngine{
		tunWriter: tunWriter,
		socksAddr: socksAddr,
		dnsSem:    make(chan struct{}, 64),
		sessions:  make(map[flowKey]*tcpSession),
	}
	if ip := net.ParseIP(gw).To4(); ip != nil {
		copy(eng.gwIP[:], ip)
		eng.hasGwIP = true
	}
	return eng
}

func (e *utunEngine) writeTun(pkt []byte) {
	e.writeMu.Lock()
	_, _ = e.tunWriter.Write(pkt)
	e.writeMu.Unlock()
}

func (e *utunEngine) sendTCPWithOpts(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, opts []byte, payload []byte) {
	pkt := buildIPv4TCPSegmentWithOpts(srcIP, dstIP, srcPort, dstPort, seq, ack, flags, 65535, opts, payload)
	e.writeTun(pkt)
}

func (e *utunEngine) sendTCP(srcIP, dstIP [4]byte, srcPort, dstPort uint16, seq, ack uint32, flags uint8, payload []byte) {
	e.sendTCPWithOpts(srcIP, dstIP, srcPort, dstPort, seq, ack, flags, nil, payload)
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

	switch proto {
	case protoTCP:
		if len(l4) >= 20 {
			e.handleTCP(srcIP, dstIP, l4)
		}
	case protoUDP:
		if len(l4) >= 8 {
			e.handleUDP(srcIP, dstIP, l4)
		}
	}
}

// MARK: - UDP Port 53 DNS-over-SOCKS5-TCP Interceptor

func (e *utunEngine) handleUDP(srcIP, dstIP [4]byte, udp []byte) {
	srcPort := binary.BigEndian.Uint16(udp[0:2])
	dstPort := binary.BigEndian.Uint16(udp[2:4])
	udpLen := int(binary.BigEndian.Uint16(udp[4:6]))
	if dstPort != 53 || udpLen < 8 || udpLen > len(udp) {
		return
	}
	query := make([]byte, udpLen-8)
	copy(query, udp[8:udpLen])
	if len(query) < 12 {
		return
	}
	select {
	case e.dnsSem <- struct{}{}:
		go func() {
			defer func() { <-e.dnsSem }()
			e.forwardDNSOverSocks5(srcIP, dstIP, srcPort, query)
		}()
	default:
		// Concurrency cap reached; client will retry DNS.
	}
}

func (e *utunEngine) forwardDNSOverSocks5(srcIP, dstIP [4]byte, srcPort uint16, query []byte) {
	targets := make([][4]byte, 0, 3)
	// If the tablet's configured DNS is the Android LocalOnlyHotspot gateway or a private/utun IP
	// (which cannot recurse upstream without NAT), route DNS over SOCKS5 TCP to public resolvers.
	if (!e.hasGwIP || dstIP != e.gwIP) && !isPrivateIPv4(dstIP) {
		targets = append(targets, dstIP)
	}
	targets = append(targets, [4]byte{223, 5, 5, 5}, [4]byte{8, 8, 8, 8})

	var resp []byte
	for _, target := range targets {
		r, err := queryDNSTcpViaSocks5(e.socksAddr, target, 53, query, 4*time.Second)
		if err == nil && len(r) >= 12 {
			resp = r
			break
		}
	}
	if resp == nil {
		return
	}
	// Reply spoofing the original dstIP:53 so macOS mDNSResponder accepts the UDP datagram.
	pkt := buildIPv4UDPPacket(dstIP, srcIP, 53, srcPort, resp)
	e.writeTun(pkt)
}

func queryDNSTcpViaSocks5(socksAddr string, dnsIP [4]byte, dnsPort uint16, query []byte, timeout time.Duration) ([]byte, error) {
	conn, err := dialSocks5TCP(socksAddr, dnsIP, dnsPort, timeout)
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))

	framed := make([]byte, 2+len(query))
	binary.BigEndian.PutUint16(framed[0:2], uint16(len(query)))
	copy(framed[2:], query)
	if _, err := conn.Write(framed); err != nil {
		return nil, err
	}
	var lenBuf [2]byte
	if _, err := io.ReadFull(conn, lenBuf[:]); err != nil {
		return nil, err
	}
	rlen := int(binary.BigEndian.Uint16(lenBuf[:]))
	if rlen < 12 || rlen > 4096 {
		return nil, fmt.Errorf("invalid dns tcp response length %d", rlen)
	}
	resp := make([]byte, rlen)
	if _, err := io.ReadFull(conn, resp); err != nil {
		return nil, err
	}
	return resp, nil
}

// MARK: - Userspace TCP Engine

func (e *utunEngine) handleTCP(srcIP, dstIP [4]byte, tcp []byte) {
	srcPort := binary.BigEndian.Uint16(tcp[0:2])
	dstPort := binary.BigEndian.Uint16(tcp[2:4])
	seq := binary.BigEndian.Uint32(tcp[4:8])
	ack := binary.BigEndian.Uint32(tcp[8:12])
	doff := int(tcp[12]>>4) * 4
	if doff < 20 || doff > len(tcp) {
		return
	}
	flags := tcp[13]
	win := binary.BigEndian.Uint16(tcp[14:16])
	opts := tcp[20:doff]
	payload := tcp[doff:]
	key := flowKey{srcIP: srcIP, dstIP: dstIP, srcPort: srcPort, dstPort: dstPort}

	if (flags&tcpSYN) != 0 && (flags&tcpACK) == 0 {
		mss, wscale := parseTCPSynOptions(opts)
		e.sessMu.Lock()
		if existing, exists := e.sessions[key]; exists {
			existing.mu.Lock()
			inTW := existing.timeWait
			existing.mu.Unlock()
			if !inTW {
				e.sessMu.Unlock()
				return
			}
			delete(e.sessions, key)
		}
		iss := uint32(time.Now().UnixNano() & 0x7FFFFFFF)
		sess := &tcpSession{
			key:        key,
			srvSeq:     iss,
			sndUna:     iss,
			cliNextSeq: seq + 1,
			cliRwnd:    uint32(win) << wscale,
			cliWscale:  wscale,
			mss:        mss,
			upCh:       make(chan []byte, 64),
			upFinCh:    make(chan struct{}),
			doneCh:     make(chan struct{}),
		}
		if sess.cliRwnd < uint32(defaultMSS) {
			sess.cliRwnd = 65535
		}
		sess.cond = sync.NewCond(&sess.mu)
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
			// Only send RST on unexpected non-FIN/non-ACK packets; ignore stray final ACKs.
			if len(payload) > 0 || (flags&tcpSYN) != 0 {
				e.sendTCP(dstIP, srcIP, dstPort, srcPort, ack, seq+uint32(len(payload)), tcpRST|tcpACK, nil)
			}
		}
		return
	}

	if (flags & tcpRST) != 0 {
		e.closeSession(sess, false)
		return
	}

	var retransmitSeg *sentSegment
	var needAck bool
	var ackSeq, ackNum uint32
	var enqPayload []byte
	var signalUpFin bool

	sess.mu.Lock()
	if sess.closed {
		sess.mu.Unlock()
		return
	}

	// 1. Process incoming ACK + window update.
	if (flags & tcpACK) != 0 {
		sess.cliRwnd = uint32(win) << sess.cliWscale
		if seqBefore(sess.sndUna, ack) && seqBeforeOrEq(ack, sess.srvSeq) {
			sess.sndUna = ack
			sess.dupAckCount = 0
			sess.lastAck = ack
			kept := sess.unacked[:0]
			for _, seg := range sess.unacked {
				if seqBefore(ack, seg.endSeq) {
					kept = append(kept, seg)
				}
			}
			sess.unacked = kept
			sess.cond.Broadcast()
		} else if ack == sess.lastAck && len(payload) == 0 && len(sess.unacked) > 0 {
			sess.dupAckCount++
			if sess.dupAckCount == 3 {
				segCopy := sess.unacked[0]
				retransmitSeg = &segCopy
				sess.unacked[0].sentAt = time.Now()
			}
		}
	}

	// 2. Process incoming in-order payload (non-blocking enqueue to upstream writer goroutine).
	if len(payload) > 0 {
		if seq == sess.cliNextSeq {
			enqPayload = make([]byte, len(payload))
			copy(enqPayload, payload)
			sess.cliNextSeq += uint32(len(payload))
			needAck = true
			ackSeq = sess.srvSeq
			ackNum = sess.cliNextSeq
		} else {
			// Out-of-order or duplicate segment: re-ACK expected cliNextSeq.
			needAck = true
			ackSeq = sess.srvSeq
			ackNum = sess.cliNextSeq
		}
	}

	// 3. Process client FIN cleanly (TCP half-close: ACK FIN & CloseWrite upstream, keep reading!).
	if (flags & tcpFIN) != 0 {
		finSeq := seq + uint32(len(payload))
		if !sess.cliFinRecvd && finSeq == sess.cliNextSeq {
			sess.cliFinRecvd = true
			sess.cliNextSeq++
			signalUpFin = true
		}
		needAck = true
		ackSeq = sess.srvSeq
		ackNum = sess.cliNextSeq
	}

	bothDone := sess.cliFinRecvd && sess.srvFinSent && seqBeforeOrEq(sess.srvSeq, sess.sndUna)
	if bothDone && !sess.timeWait {
		sess.timeWait = true
		go e.expireTimeWait(sess)
	}
	sess.mu.Unlock()

	if enqPayload != nil {
		select {
		case sess.upCh <- enqPayload:
		case <-sess.doneCh:
		default:
			// Upstream buffer full; reset connection rather than blocking tun read loop.
			e.closeSession(sess, true)
			return
		}
	}
	if signalUpFin {
		sess.upFinOnce.Do(func() { close(sess.upFinCh) })
	}
	if retransmitSeg != nil {
		e.sendTCPWithOpts(dstIP, srcIP, dstPort, srcPort, retransmitSeg.seq, ackNum, retransmitSeg.flags, retransmitSeg.opts, retransmitSeg.payload)
	}
	if needAck {
		e.sendTCP(dstIP, srcIP, dstPort, srcPort, ackSeq, ackNum, tcpACK, nil)
	}
}

func (e *utunEngine) enqueueAndSend(sess *tcpSession, flags uint8, opts []byte, payload []byte) bool {
	payloadCopy := make([]byte, len(payload))
	copy(payloadCopy, payload)
	optsCopy := make([]byte, len(opts))
	copy(optsCopy, opts)

	sess.mu.Lock()
	for !sess.closed {
		inFlight := int(int32(sess.srvSeq - sess.sndUna))
		winLimit := int(sess.cliRwnd)
		if winLimit > maxInFlightBytes {
			winLimit = maxInFlightBytes
		}
		if winLimit < int(sess.mss) {
			winLimit = int(sess.mss)
		}
		if len(payloadCopy) == 0 || inFlight+len(payloadCopy) <= winLimit {
			break
		}
		sess.cond.Wait()
	}
	if sess.closed {
		sess.mu.Unlock()
		return false
	}
	seq := sess.srvSeq
	segLen := uint32(len(payloadCopy))
	if (flags & tcpSYN) != 0 {
		segLen++
	}
	if (flags & tcpFIN) != 0 {
		segLen++
	}
	sess.srvSeq += segLen
	ack := sess.cliNextSeq
	if segLen > 0 {
		sess.unacked = append(sess.unacked, sentSegment{
			seq:     seq,
			endSeq:  seq + segLen,
			flags:   flags,
			opts:    optsCopy,
			payload: payloadCopy,
			sentAt:  time.Now(),
		})
	}
	sess.mu.Unlock()

	e.sendTCPWithOpts(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, seq, ack, flags, optsCopy, payloadCopy)
	return true
}

func (e *utunEngine) retransmitLoop(sess *tcpSession) {
	ticker := time.NewTicker(150 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-sess.doneCh:
			return
		case now := <-ticker.C:
			var toResend *sentSegment
			var ack uint32
			abort := false

			sess.mu.Lock()
			if sess.closed {
				sess.mu.Unlock()
				return
			}
			if len(sess.unacked) > 0 {
				seg := &sess.unacked[0]
				rto := rtoInitial << uint(minInt(seg.retries, 4))
				if now.Sub(seg.sentAt) >= rto {
					if seg.retries >= maxRetransmits {
						abort = true
					} else {
						seg.retries++
						seg.sentAt = now
						copySeg := *seg
						toResend = &copySeg
						ack = sess.cliNextSeq
					}
				}
			}
			sess.mu.Unlock()

			if abort {
				e.closeSession(sess, true)
				return
			}
			if toResend != nil {
				e.sendTCPWithOpts(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, toResend.seq, ack, toResend.flags, toResend.opts, toResend.payload)
			}
		}
	}
}

func (e *utunEngine) writePump(sess *tcpSession, conn net.Conn) {
	for {
		select {
		case data := <-sess.upCh:
			if _, err := conn.Write(data); err != nil {
				e.closeSession(sess, true)
				return
			}
		case <-sess.upFinCh:
			// Drain any queued data before half-closing write direction.
			for {
				select {
				case data := <-sess.upCh:
					if _, err := conn.Write(data); err != nil {
						e.closeSession(sess, true)
						return
					}
				default:
					if tc, ok := conn.(*net.TCPConn); ok {
						_ = tc.CloseWrite()
					}
					return
				}
			}
		case <-sess.doneCh:
			return
		}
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
	mss := sess.mss
	sess.mu.Unlock()

	// Send SYN|ACK with MSS option so macOS matches our utun MTU.
	mssOpt := []byte{0x02, 0x04, byte(mss >> 8), byte(mss & 0xFF)}
	if !e.enqueueAndSend(sess, tcpSYN|tcpACK, mssOpt, nil) {
		conn.Close()
		return
	}

	go e.retransmitLoop(sess)
	go e.writePump(sess, conn)

	buf := make([]byte, int(mss))
	for {
		n, rerr := conn.Read(buf)
		if n > 0 {
			if !e.enqueueAndSend(sess, tcpPSH|tcpACK, nil, buf[:n]) {
				return
			}
		}
		if rerr != nil {
			sess.mu.Lock()
			alreadySent := sess.srvFinSent || sess.closed
			if !alreadySent {
				sess.srvFinSent = true
			}
			sess.mu.Unlock()
			if !alreadySent {
				_ = e.enqueueAndSend(sess, tcpFIN|tcpACK, nil, nil)
			}
			// Keep session in TIME_WAIT briefly so final client ACK/FIN never triggers RST!
			sess.mu.Lock()
			if !sess.timeWait && !sess.closed {
				sess.timeWait = true
				go e.expireTimeWait(sess)
			}
			sess.mu.Unlock()
			return
		}
	}
}

func (e *utunEngine) expireTimeWait(sess *tcpSession) {
	timer := time.NewTimer(timeWaitLinger)
	defer timer.Stop()
	select {
	case <-timer.C:
		e.closeSession(sess, false)
	case <-sess.doneCh:
	}
}

func (e *utunEngine) closeSession(sess *tcpSession, sendRst bool) {
	e.sessMu.Lock()
	if cur, ok := e.sessions[sess.key]; ok && cur == sess {
		delete(e.sessions, sess.key)
	}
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
	sess.cond.Broadcast()
	sess.mu.Unlock()

	sess.doneOnce.Do(func() { close(sess.doneCh) })
	if conn != nil {
		conn.Close()
	}
	if sendRst {
		e.sendTCP(sess.key.dstIP, sess.key.srcIP, sess.key.dstPort, sess.key.srcPort, seq, ack, tcpRST|tcpACK, nil)
	}
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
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

	eng := newUtunEngine(tunFile, *socksAddr, *gw)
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
