package main

import (
	"bytes"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"strconv"
	"strings"
	"time"
)

const (
	remoteVersion = 1
	authTagSize   = 16
	commandSize   = 20 + authTagSize
	ackSize       = 16 + authTagSize
	configSize    = 20 + authTagSize
)

var (
	errNoS3ACK = errors.New("No authenticated S3 configuration ACK received")

	commandMagic   = [4]byte{'P', '4', 'R', 'C'}
	ackMagic       = [4]byte{'P', '4', 'R', 'A'}
	configMagic    = [4]byte{'S', '3', 'C', 'F'}
	configAckMagic = [4]byte{'S', '3', 'C', 'A'}
	discoverMagic  = [4]byte{'S', '3', 'D', 'Q'}
	discoveryMagic = [4]byte{'S', '3', 'D', 'R'}
	commandCodes   = map[string]byte{
		"aperture-up":   1,
		"aperture-down": 2,
		"shoot":         3,
	}
	ackResultNames = map[byte]string{
		0: "ACCEPTED",
		1: "DUPLICATE",
		2: "INVALID_PACKET",
		3: "AUTH_FAILED",
		4: "QUEUE_FULL",
		5: "REMOTE_DISABLED",
	}
)

type RemoteSettings struct {
	Host     string
	Port     int
	Key      string
	SenderID uint32
	Repeat   int
	Timeout  time.Duration
}

type RemoteACK struct {
	Result   byte
	Command  byte
	SenderID uint32
	Sequence uint32
}

type ConfigACK struct {
	Result     byte
	TargetPort uint16
	SenderID   uint32
	TargetIP   net.IP
	Nonce      uint32
}

type ProvisionResult struct {
	Peer    *net.UDPAddr
	LocalIP net.IP
	ACK     ConfigACK
}

type S3Discovery struct {
	SenderID uint32
	Nonce    uint32
}

type S3DiscoveryResult struct {
	Peer      *net.UDPAddr
	LocalIP   net.IP
	Discovery S3Discovery
}

func makeAuthTag(data []byte, key string) []byte {
	mac := hmac.New(sha256.New, []byte(key))
	_, _ = mac.Write(data)
	return mac.Sum(nil)[:authTagSize]
}

func encodeCommand(command byte, senderID, sequence, timestamp uint32, key string) []byte {
	packet := make([]byte, commandSize)
	copy(packet[0:4], commandMagic[:])
	packet[4] = remoteVersion
	packet[5] = command
	binary.BigEndian.PutUint16(packet[6:8], 0)
	binary.BigEndian.PutUint32(packet[8:12], senderID)
	binary.BigEndian.PutUint32(packet[12:16], sequence)
	binary.BigEndian.PutUint32(packet[16:20], timestamp)
	copy(packet[20:], makeAuthTag(packet[:20], key))
	return packet
}

func decodeACK(packet []byte, key string) (RemoteACK, error) {
	if len(packet) != ackSize {
		return RemoteACK{}, errors.New("invalid ACK packet length")
	}
	if !bytes.Equal(packet[:4], ackMagic[:]) || packet[4] != remoteVersion || packet[7] != 0 {
		return RemoteACK{}, errors.New("invalid ACK header")
	}
	if _, ok := ackResultNames[packet[5]]; !ok {
		return RemoteACK{}, errors.New("unknown ACK result")
	}
	if !hmac.Equal(packet[16:], makeAuthTag(packet[:16], key)) {
		return RemoteACK{}, errors.New("ACK authentication failed")
	}
	return RemoteACK{
		Result:   packet[5],
		Command:  packet[6],
		SenderID: binary.BigEndian.Uint32(packet[8:12]),
		Sequence: binary.BigEndian.Uint32(packet[12:16]),
	}, nil
}

func encodeACK(result, command byte, senderID, sequence uint32, key string) []byte {
	packet := make([]byte, ackSize)
	copy(packet[:4], ackMagic[:])
	packet[4] = remoteVersion
	packet[5] = result
	packet[6] = command
	binary.BigEndian.PutUint32(packet[8:12], senderID)
	binary.BigEndian.PutUint32(packet[12:16], sequence)
	copy(packet[16:], makeAuthTag(packet[:16], key))
	return packet
}

func validateRemoteSettings(cfg Config) (RemoteSettings, error) {
	host := strings.TrimSpace(cfg.P4Remote.Host)
	if host == "" {
		return RemoteSettings{}, errors.New("P4 host를 입력하세요")
	}
	port, err := parsePort(cfg.P4Remote.Port, "P4 UDP 포트")
	if err != nil {
		return RemoteSettings{}, err
	}
	if len(cfg.P4Remote.Key) < 16 ||
		cfg.P4Remote.Key == "change-me" || cfg.P4Remote.Key == "not-configured" {
		return RemoteSettings{}, errors.New("P4 HMAC 키는 설정된 16자 이상의 값이어야 합니다")
	}
	senderID, err := parseUint32(string(cfg.S3Sender.SenderID))
	if err != nil {
		return RemoteSettings{}, fmt.Errorf("Sender ID: %w", err)
	}
	repeat, err := strconv.Atoi(strings.TrimSpace(string(cfg.S3Sender.Repeat)))
	if err != nil || (repeat != 1 && repeat != 3) {
		return RemoteSettings{}, errors.New("Repeat는 1 또는 3이어야 합니다")
	}
	timeoutSeconds, err := strconv.ParseFloat(strings.TrimSpace(string(cfg.S3Sender.Timeout)), 64)
	if err != nil || timeoutSeconds < 0.1 || timeoutSeconds > 30 {
		return RemoteSettings{}, errors.New("ACK 제한 시간은 0.1~30초여야 합니다")
	}
	return RemoteSettings{
		Host:     host,
		Port:     port,
		Key:      cfg.P4Remote.Key,
		SenderID: senderID,
		Repeat:   repeat,
		Timeout:  time.Duration(timeoutSeconds * float64(time.Second)),
	}, nil
}

func parseUint32(value string) (uint32, error) {
	parsed, err := strconv.ParseUint(strings.TrimSpace(value), 0, 32)
	if err != nil {
		return 0, errors.New("uint32 값이어야 합니다")
	}
	return uint32(parsed), nil
}

func sendRemoteCommand(settings RemoteSettings, commandName string, sequence uint32) ([]*RemoteACK, error) {
	command, ok := commandCodes[commandName]
	if !ok {
		return nil, errors.New("unknown remote command")
	}
	if sequence == 0 {
		sequence = uint32(time.Now().UnixMilli())
	}
	address, err := net.ResolveUDPAddr("udp4", net.JoinHostPort(settings.Host, strconv.Itoa(settings.Port)))
	if err != nil {
		return nil, err
	}
	conn, err := net.DialUDP("udp4", nil, address)
	if err != nil {
		return nil, err
	}
	defer conn.Close()

	packet := encodeCommand(command, settings.SenderID, sequence, uint32(time.Now().Unix()), settings.Key)
	results := make([]*RemoteACK, 0, settings.Repeat)
	buffer := make([]byte, 128)
	for attempt := 0; attempt < settings.Repeat; attempt++ {
		if err := conn.SetDeadline(time.Now().Add(settings.Timeout)); err != nil {
			return nil, err
		}
		if _, err := conn.Write(packet); err != nil {
			return nil, err
		}
		n, err := conn.Read(buffer)
		if netErr, ok := err.(net.Error); ok && netErr.Timeout() {
			results = append(results, nil)
		} else if err != nil {
			return nil, err
		} else {
			ack, err := decodeACK(buffer[:n], settings.Key)
			if err != nil {
				return nil, err
			}
			if ack.SenderID != settings.SenderID || ack.Sequence != sequence {
				return nil, errors.New("ACK does not match the transmitted command")
			}
			results = append(results, &ack)
		}
		if attempt+1 < settings.Repeat {
			time.Sleep(150 * time.Millisecond)
		}
	}
	return results, nil
}

func usableUnicastIPv4(ip net.IP) bool {
	ip4 := ip.To4()
	return ip4 != nil && !ip4.IsUnspecified() && !ip4.IsLoopback() &&
		!ip4.IsMulticast() && !ip4.IsLinkLocalUnicast()
}

func encodeS3Config(target net.IP, targetPort uint16, senderID, nonce uint32, key string) ([]byte, error) {
	ip4 := target.To4()
	if !usableUnicastIPv4(ip4) {
		return nil, errors.New("P4 target must be a usable unicast IPv4 address")
	}
	packet := make([]byte, configSize)
	copy(packet[:4], configMagic[:])
	packet[4] = remoteVersion
	packet[5] = 1
	binary.BigEndian.PutUint16(packet[6:8], targetPort)
	binary.BigEndian.PutUint32(packet[8:12], senderID)
	binary.BigEndian.PutUint32(packet[12:16], binary.BigEndian.Uint32(ip4))
	binary.BigEndian.PutUint32(packet[16:20], nonce)
	copy(packet[20:], makeAuthTag(packet[:20], key))
	return packet, nil
}

func decodeS3ConfigACK(packet []byte, key string) (ConfigACK, error) {
	if len(packet) != configSize {
		return ConfigACK{}, errors.New("invalid S3 config ACK length")
	}
	if !bytes.Equal(packet[:4], configAckMagic[:]) || packet[4] != remoteVersion || packet[5] > 2 {
		return ConfigACK{}, errors.New("invalid S3 config ACK header")
	}
	if !hmac.Equal(packet[20:], makeAuthTag(packet[:20], key)) {
		return ConfigACK{}, errors.New("S3 config ACK authentication failed")
	}
	ipValue := binary.BigEndian.Uint32(packet[12:16])
	ip := net.IPv4(byte(ipValue>>24), byte(ipValue>>16), byte(ipValue>>8), byte(ipValue))
	return ConfigACK{
		Result:     packet[5],
		TargetPort: binary.BigEndian.Uint16(packet[6:8]),
		SenderID:   binary.BigEndian.Uint32(packet[8:12]),
		TargetIP:   ip,
		Nonce:      binary.BigEndian.Uint32(packet[16:20]),
	}, nil
}

func encodeS3ConfigACK(result byte, target net.IP, targetPort uint16, senderID, nonce uint32, key string) []byte {
	packet := make([]byte, configSize)
	copy(packet[:4], configAckMagic[:])
	packet[4] = remoteVersion
	packet[5] = result
	binary.BigEndian.PutUint16(packet[6:8], targetPort)
	binary.BigEndian.PutUint32(packet[8:12], senderID)
	binary.BigEndian.PutUint32(packet[12:16], binary.BigEndian.Uint32(target.To4()))
	binary.BigEndian.PutUint32(packet[16:20], nonce)
	copy(packet[20:], makeAuthTag(packet[:20], key))
	return packet
}

func encodeS3Discover(nonce uint32, key string) []byte {
	packet := make([]byte, configSize)
	copy(packet[:4], discoverMagic[:])
	packet[4] = remoteVersion
	packet[5] = 1
	binary.BigEndian.PutUint32(packet[12:16], nonce)
	copy(packet[20:], makeAuthTag(packet[:20], key))
	return packet
}

func encodeS3DiscoverResponse(senderID, nonce uint32, key string) []byte {
	packet := make([]byte, configSize)
	copy(packet[:4], discoveryMagic[:])
	packet[4] = remoteVersion
	packet[5] = 1
	binary.BigEndian.PutUint32(packet[8:12], senderID)
	binary.BigEndian.PutUint32(packet[12:16], nonce)
	binary.BigEndian.PutUint32(packet[16:20], 1) // bit 0: S3 config v1
	copy(packet[20:], makeAuthTag(packet[:20], key))
	return packet
}

func decodeS3DiscoverResponse(packet []byte, key string) (S3Discovery, error) {
	if len(packet) != configSize {
		return S3Discovery{}, errors.New("invalid S3 discovery response length")
	}
	if !bytes.Equal(packet[:4], discoveryMagic[:]) || packet[4] != remoteVersion || packet[5] != 1 {
		return S3Discovery{}, errors.New("invalid S3 discovery response header")
	}
	if !hmac.Equal(packet[20:], makeAuthTag(packet[:20], key)) {
		return S3Discovery{}, errors.New("S3 discovery response authentication failed")
	}
	senderID := binary.BigEndian.Uint32(packet[8:12])
	if senderID == 0 || senderID == ^uint32(0) {
		return S3Discovery{}, errors.New("invalid S3 sender ID")
	}
	return S3Discovery{SenderID: senderID, Nonce: binary.BigEndian.Uint32(packet[12:16])}, nil
}

func randomUint32() (uint32, error) {
	var data [4]byte
	if _, err := rand.Read(data[:]); err != nil {
		return 0, err
	}
	return binary.BigEndian.Uint32(data[:]), nil
}

func localIPv4Addresses() []net.IP {
	interfaces, err := net.Interfaces()
	if err != nil {
		return nil
	}
	var result []net.IP
	seen := make(map[string]bool)
	for _, iface := range interfaces {
		if iface.Flags&net.FlagUp == 0 {
			continue
		}
		addresses, err := iface.Addrs()
		if err != nil {
			continue
		}
		for _, address := range addresses {
			ip, _, err := net.ParseCIDR(address.String())
			if err != nil || !usableUnicastIPv4(ip) || seen[ip.String()] {
				continue
			}
			seen[ip.String()] = true
			result = append(result, ip.To4())
		}
	}
	return result
}

func discoverS3(configPort int, timeout time.Duration, destination net.IP, key string) (S3DiscoveryResult, error) {
	if configPort < 1 || configPort > 65535 {
		return S3DiscoveryResult{}, errors.New("S3 config UDP 포트는 1~65535 범위여야 합니다")
	}
	if destination == nil {
		destination = net.IPv4bcast
	}
	nonce, err := randomUint32()
	if err != nil {
		return S3DiscoveryResult{}, err
	}
	packet := encodeS3Discover(nonce, key)
	localIPs := localIPv4Addresses()
	if !destination.Equal(net.IPv4bcast) {
		localIPs = []net.IP{net.IPv4zero}
	}
	if len(localIPs) == 0 {
		localIPs = []net.IP{net.IPv4zero}
	}
	type candidate struct {
		result S3DiscoveryResult
		err    error
	}
	results := make(chan candidate, len(localIPs))
	for _, localIP := range localIPs {
		go func(localIP net.IP) {
			conn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: localIP})
			if err != nil {
				results <- candidate{err: err}
				return
			}
			defer conn.Close()
			if err := enableBroadcast(conn); err != nil {
				results <- candidate{err: err}
				return
			}
			_ = conn.SetDeadline(time.Now().Add(timeout))
			if _, err := conn.WriteToUDP(packet, &net.UDPAddr{IP: destination, Port: configPort}); err != nil {
				results <- candidate{err: err}
				return
			}
			buffer := make([]byte, 128)
			for {
				n, peer, err := conn.ReadFromUDP(buffer)
				if err != nil {
					results <- candidate{err: err}
					return
				}
				discovery, err := decodeS3DiscoverResponse(buffer[:n], key)
				if err != nil || discovery.Nonce != nonce {
					continue
				}
				results <- candidate{result: S3DiscoveryResult{Peer: peer, LocalIP: localIP, Discovery: discovery}}
				return
			}
		}(localIP)
	}
	for range localIPs {
		candidate := <-results
		if candidate.err == nil {
			return candidate.result, nil
		}
	}
	return S3DiscoveryResult{}, errNoS3ACK
}

func provisionS3Target(settings RemoteSettings, configPort int, attempts int, destination net.IP) (ProvisionResult, error) {
	if configPort < 1 || configPort > 65535 {
		return ProvisionResult{}, errors.New("S3 config UDP 포트는 1~65535 범위여야 합니다")
	}
	target := net.ParseIP(settings.Host)
	if target == nil {
		addresses, err := net.LookupIP(settings.Host)
		if err != nil {
			return ProvisionResult{}, err
		}
		for _, candidate := range addresses {
			if candidate.To4() != nil {
				target = candidate
				break
			}
		}
	}
	if target == nil || !usableUnicastIPv4(target) {
		return ProvisionResult{}, errors.New("P4 host에서 사용 가능한 IPv4 주소를 찾지 못했습니다")
	}
	nonce, err := randomUint32()
	if err != nil {
		return ProvisionResult{}, err
	}
	packet, err := encodeS3Config(target, uint16(settings.Port), settings.SenderID, nonce, settings.Key)
	if err != nil {
		return ProvisionResult{}, err
	}
	if destination == nil {
		destination = net.IPv4bcast
	}
	localIPs := localIPv4Addresses()
	if !destination.Equal(net.IPv4bcast) {
		localIPs = []net.IP{net.IPv4zero}
	}
	if len(localIPs) == 0 {
		localIPs = []net.IP{net.IPv4zero}
	}

	type provisionSocket struct {
		conn    *net.UDPConn
		localIP net.IP
	}
	var sockets []provisionSocket
	for _, localIP := range localIPs {
		conn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: localIP, Port: 0})
		if err != nil {
			continue
		}
		if err := enableBroadcast(conn); err != nil {
			_ = conn.Close()
			continue
		}
		sockets = append(sockets, provisionSocket{conn: conn, localIP: localIP})
	}
	if len(sockets) == 0 {
		return ProvisionResult{}, errors.New("활성 네트워크 어댑터에서 UDP 소켓을 열지 못했습니다")
	}
	defer func() {
		for _, socket := range sockets {
			_ = socket.conn.Close()
		}
	}()

	type response struct {
		result ProvisionResult
	}
	for attempt := 0; attempt < attempts; attempt++ {
		deadline := time.Now().Add(settings.Timeout)
		responses := make(chan response, len(sockets))
		done := make(chan struct{}, len(sockets))
		launched := 0
		for _, socket := range sockets {
			if _, err := socket.conn.WriteToUDP(packet, &net.UDPAddr{IP: destination, Port: configPort}); err != nil {
				continue
			}
			launched++
			_ = socket.conn.SetReadDeadline(deadline)
			go func(socket provisionSocket) {
				defer func() { done <- struct{}{} }()
				buffer := make([]byte, 128)
				n, peer, err := socket.conn.ReadFromUDP(buffer)
				if err != nil {
					return
				}
				ack, err := decodeS3ConfigACK(buffer[:n], settings.Key)
				if err != nil || ack.SenderID != settings.SenderID || ack.Nonce != nonce ||
					!ack.TargetIP.Equal(target) || int(ack.TargetPort) != settings.Port {
					return
				}
				responses <- response{ProvisionResult{Peer: peer, LocalIP: socket.localIP, ACK: ack}}
			}(socket)
		}
		timer := time.NewTimer(time.Until(deadline))
		select {
		case received := <-responses:
			if !timer.Stop() {
				select {
				case <-timer.C:
				default:
				}
			}
			return received.result, nil
		case <-timer.C:
			for index := 0; index < launched; index++ {
				<-done
			}
			select {
			case received := <-responses:
				return received.result, nil
			default:
			}
		}
	}
	return ProvisionResult{}, errNoS3ACK
}
