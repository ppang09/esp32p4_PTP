package main

import (
	"bufio"
	"context"
	"crypto/subtle"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const ftpDataTimeout = 30 * time.Second

// FTPServer implements the authenticated, IPv4 FTP upload subset used by
// Canon cameras. It deliberately has no anonymous login or FTPS support.
type FTPServer struct {
	Bind        string
	Port        int
	PassivePort int
	Output      string
	Username    string
	Password    string
	Report      func(string)
	Saved       func(string)
}

type ftpSession struct {
	server          *FTPServer
	control         net.Conn
	reader          *bufio.Reader
	usernameOK      bool
	authenticated   bool
	passiveListener net.Listener
	activeAddress   string
	workingDir      string
}

func (server *FTPServer) report(message string) {
	if server.Report != nil {
		server.Report(message)
	}
}

func (server *FTPServer) Run(ctx context.Context) error {
	if err := os.MkdirAll(server.Output, 0o755); err != nil {
		server.report("SERVER_ERROR " + err.Error())
		server.report("STOPPED")
		return err
	}
	address := net.JoinHostPort(server.Bind, strconv.Itoa(server.Port))
	listener, err := net.Listen("tcp4", address)
	if err != nil {
		server.report("SERVER_ERROR " + err.Error())
		server.report("STOPPED")
		return err
	}

	var sessionsMu sync.Mutex
	sessions := make(map[net.Conn]struct{})
	var sessionsWG sync.WaitGroup
	stopping := make(chan struct{})
	go func() {
		select {
		case <-ctx.Done():
			_ = listener.Close()
			sessionsMu.Lock()
			for conn := range sessions {
				_ = conn.Close()
			}
			sessionsMu.Unlock()
		case <-stopping:
		}
	}()
	defer close(stopping)
	defer func() {
		sessionsWG.Wait()
		server.report("STOPPED")
	}()

	server.report("LISTENING " + listener.Addr().String())
	for {
		conn, acceptErr := listener.Accept()
		if acceptErr != nil {
			if ctx.Err() != nil || errors.Is(acceptErr, net.ErrClosed) {
				return nil
			}
			server.report("ERROR " + acceptErr.Error())
			continue
		}
		sessionsMu.Lock()
		sessions[conn] = struct{}{}
		sessionsMu.Unlock()
		sessionsWG.Add(1)
		go func() {
			defer sessionsWG.Done()
			defer conn.Close()
			defer func() {
				sessionsMu.Lock()
				delete(sessions, conn)
				sessionsMu.Unlock()
			}()
			server.report("FTP_CONNECTED " + conn.RemoteAddr().String())
			session := &ftpSession{
				server: server, control: conn, reader: bufio.NewReaderSize(conn, 4096), workingDir: "/",
			}
			if sessionErr := session.run(); sessionErr != nil &&
				!errors.Is(sessionErr, net.ErrClosed) && !errors.Is(sessionErr, io.EOF) {
				server.report("FTP_ERROR " + sessionErr.Error())
			}
		}()
	}
}

func (session *ftpSession) run() error {
	defer session.closeDataEndpoint()
	if err := session.reply(220, "Canon Tether FTP ready"); err != nil {
		return err
	}
	for {
		if err := session.control.SetReadDeadline(time.Now().Add(5 * time.Minute)); err != nil {
			return err
		}
		line, err := session.reader.ReadString('\n')
		if err != nil {
			return err
		}
		line = strings.TrimRight(line, "\r\n")
		command, argument := splitFTPCommand(line)
		switch command {
		case "USER":
			session.authenticated = false
			session.usernameOK = secureFTPValueEqual(argument, session.server.Username)
			if err := session.reply(331, "Password required"); err != nil {
				return err
			}
		case "PASS":
			if session.usernameOK && secureFTPValueEqual(argument, session.server.Password) {
				session.authenticated = true
				if err := session.reply(230, "Login successful"); err != nil {
					return err
				}
			} else {
				session.server.report("FTP_AUTH_FAIL")
				if err := session.reply(530, "Login incorrect"); err != nil {
					return err
				}
			}
		case "TYPE":
			if !session.requireLogin() {
				continue
			}
			if err := session.reply(200, "Type set to I"); err != nil {
				return err
			}
		case "SYST":
			if err := session.reply(215, "UNIX Type: L8"); err != nil {
				return err
			}
		case "FEAT":
			if _, err := io.WriteString(session.control, "211-Features\r\n UTF8\r\n SIZE\r\n MDTM\r\n211 End\r\n"); err != nil {
				return err
			}
		case "OPTS":
			if strings.EqualFold(argument, "UTF8 ON") {
				if err := session.reply(200, "UTF8 enabled"); err != nil {
					return err
				}
			} else if err := session.reply(501, "Unsupported option"); err != nil {
				return err
			}
		case "MODE":
			if !strings.EqualFold(argument, "S") {
				if err := session.reply(504, "Only stream mode is supported"); err != nil {
					return err
				}
				continue
			}
			if err := session.reply(200, "Stream mode selected"); err != nil {
				return err
			}
		case "STRU":
			if !strings.EqualFold(argument, "F") {
				if err := session.reply(504, "Only file structure is supported"); err != nil {
					return err
				}
				continue
			}
			if err := session.reply(200, "File structure selected"); err != nil {
				return err
			}
		case "ALLO":
			if err := session.reply(200, "Allocation not required"); err != nil {
				return err
			}
		case "CLNT":
			if err := session.reply(200, "Client noted"); err != nil {
				return err
			}
		case "PWD", "XPWD":
			if !session.requireLogin() {
				continue
			}
			quoted := strings.ReplaceAll(session.workingDir, `"`, `""`)
			if err := session.reply(257, `"`+quoted+`" is the current directory`); err != nil {
				return err
			}
		case "MKD", "XMKD":
			if !session.requireLogin() {
				continue
			}
			virtualPath, err := session.makeDirectory(argument)
			if err != nil {
				_ = session.reply(550, "Cannot create directory")
				continue
			}
			quoted := strings.ReplaceAll(virtualPath, `"`, `""`)
			if err := session.reply(257, `"`+quoted+`" created`); err != nil {
				return err
			}
		case "CWD", "XCWD":
			if !session.requireLogin() {
				continue
			}
			if err := session.changeDirectory(argument); err != nil {
				_ = session.reply(550, "Directory unavailable")
				continue
			}
			if err := session.reply(250, "Directory changed"); err != nil {
				return err
			}
		case "CDUP", "XCUP":
			if !session.requireLogin() {
				continue
			}
			session.workingDir = path.Dir(session.workingDir)
			if session.workingDir == "." {
				session.workingDir = "/"
			}
			if err := session.reply(250, "Directory changed"); err != nil {
				return err
			}
		case "PASV":
			if !session.requireLogin() {
				continue
			}
			if err := session.enterPassiveMode(); err != nil {
				_ = session.reply(425, "Cannot open passive connection")
				continue
			}
		case "PORT":
			if !session.requireLogin() {
				continue
			}
			if err := session.enterActiveMode(argument); err != nil {
				_ = session.reply(501, "Invalid PORT address")
				continue
			}
			if err := session.reply(200, "PORT command successful"); err != nil {
				return err
			}
		case "STOR":
			if !session.requireLogin() {
				continue
			}
			if err := session.store(argument); err != nil {
				session.server.report("FTP_ERROR " + err.Error())
			}
		case "LIST", "NLST":
			if !session.requireLogin() {
				continue
			}
			if err := session.sendListing(argument, command == "LIST"); err != nil {
				session.server.report("FTP_ERROR " + err.Error())
			}
		case "SIZE", "MDTM":
			if !session.requireLogin() {
				continue
			}
			target, err := session.resolvePath(argument)
			if err != nil {
				_ = session.reply(550, "File unavailable")
				continue
			}
			info, err := os.Stat(target)
			if err != nil || info.IsDir() {
				_ = session.reply(550, "File unavailable")
				continue
			}
			value := strconv.FormatInt(info.Size(), 10)
			if command == "MDTM" {
				value = info.ModTime().UTC().Format("20060102150405")
			}
			if err := session.reply(213, value); err != nil {
				return err
			}
		case "NOOP":
			if err := session.reply(200, "OK"); err != nil {
				return err
			}
		case "QUIT":
			return session.reply(221, "Goodbye")
		default:
			if err := session.reply(502, "Command not implemented"); err != nil {
				return err
			}
		}
	}
}

func splitFTPCommand(line string) (string, string) {
	line = strings.TrimLeft(line, " \t")
	separator := strings.IndexAny(line, " \t")
	if separator < 0 {
		return strings.ToUpper(line), ""
	}
	command := line[:separator]
	argument := strings.TrimLeft(line[separator:], " \t")
	return strings.ToUpper(command), argument
}

func secureFTPValueEqual(received, expected string) bool {
	return subtle.ConstantTimeCompare([]byte(received), []byte(expected)) == 1
}

func (session *ftpSession) reply(code int, message string) error {
	_, err := fmt.Fprintf(session.control, "%d %s\r\n", code, message)
	return err
}

func (session *ftpSession) requireLogin() bool {
	if session.authenticated {
		return true
	}
	_ = session.reply(530, "Please login with USER and PASS")
	return false
}

func (session *ftpSession) enterPassiveMode() error {
	session.closeDataEndpoint()
	listener, err := net.Listen("tcp4", net.JoinHostPort(session.server.Bind, strconv.Itoa(session.server.PassivePort)))
	if err != nil {
		return err
	}
	session.passiveListener = listener
	localIP, _, err := net.SplitHostPort(session.control.LocalAddr().String())
	if err != nil {
		session.closeDataEndpoint()
		return err
	}
	ip := net.ParseIP(localIP).To4()
	if ip == nil {
		session.closeDataEndpoint()
		return errors.New("PASV requires IPv4")
	}
	_, portText, err := net.SplitHostPort(listener.Addr().String())
	if err != nil {
		session.closeDataEndpoint()
		return err
	}
	port, _ := strconv.Atoi(portText)
	return session.reply(227, fmt.Sprintf(
		"Entering Passive Mode (%d,%d,%d,%d,%d,%d)",
		ip[0], ip[1], ip[2], ip[3], port/256, port%256,
	))
}

func (session *ftpSession) enterActiveMode(argument string) error {
	parts := strings.Split(argument, ",")
	if len(parts) != 6 {
		return errors.New("PORT requires six numbers")
	}
	values := make([]int, len(parts))
	for index, part := range parts {
		value, err := strconv.Atoi(strings.TrimSpace(part))
		if err != nil || value < 0 || value > 255 {
			return errors.New("invalid PORT number")
		}
		values[index] = value
	}
	port := values[4]*256 + values[5]
	if port == 0 {
		return errors.New("invalid PORT port")
	}
	requestedIP := net.IPv4(byte(values[0]), byte(values[1]), byte(values[2]), byte(values[3])).String()
	remoteIP, _, err := net.SplitHostPort(session.control.RemoteAddr().String())
	if err != nil || !net.ParseIP(remoteIP).Equal(net.ParseIP(requestedIP)) {
		return errors.New("PORT address must match control peer")
	}
	session.closeDataEndpoint()
	session.activeAddress = net.JoinHostPort(requestedIP, strconv.Itoa(port))
	return nil
}

func (session *ftpSession) closeDataEndpoint() {
	if session.passiveListener != nil {
		_ = session.passiveListener.Close()
		session.passiveListener = nil
	}
	session.activeAddress = ""
}

func (session *ftpSession) openDataConnection() (net.Conn, error) {
	if session.passiveListener != nil {
		if tcpListener, ok := session.passiveListener.(*net.TCPListener); ok {
			_ = tcpListener.SetDeadline(time.Now().Add(ftpDataTimeout))
		}
		conn, err := session.passiveListener.Accept()
		_ = session.passiveListener.Close()
		session.passiveListener = nil
		return conn, err
	}
	if session.activeAddress != "" {
		address := session.activeAddress
		session.activeAddress = ""
		return net.DialTimeout("tcp4", address, ftpDataTimeout)
	}
	return nil, errors.New("use PORT or PASV first")
}

func (session *ftpSession) resolvePath(name string) (string, error) {
	if strings.TrimSpace(name) == "" || strings.ContainsRune(name, '\x00') {
		return "", errors.New("invalid empty FTP path")
	}
	ftpPath := strings.ReplaceAll(name, "\\", "/")
	for _, component := range strings.Split(ftpPath, "/") {
		if component == ".." {
			return "", errors.New("FTP parent paths are not allowed")
		}
	}
	virtualPath := path.Clean(ftpPath)
	if !strings.HasPrefix(ftpPath, "/") {
		virtualPath = path.Clean(path.Join(session.workingDir, ftpPath))
	}
	if !strings.HasPrefix(virtualPath, "/") {
		virtualPath = "/" + virtualPath
	}
	root, err := filepath.Abs(session.server.Output)
	if err != nil {
		return "", err
	}
	candidate, err := filepath.Abs(filepath.Join(root, filepath.FromSlash(strings.TrimPrefix(virtualPath, "/"))))
	if err != nil {
		return "", err
	}
	relative, err := filepath.Rel(root, candidate)
	if err != nil || relative == ".." || strings.HasPrefix(relative, ".."+string(filepath.Separator)) {
		return "", errors.New("FTP path escapes output folder")
	}
	return candidate, nil
}

func (session *ftpSession) virtualPath(name string) (string, error) {
	resolved, err := session.resolvePath(name)
	if err != nil {
		return "", err
	}
	root, err := filepath.Abs(session.server.Output)
	if err != nil {
		return "", err
	}
	relative, err := filepath.Rel(root, resolved)
	if err != nil {
		return "", err
	}
	if relative == "." {
		return "/", nil
	}
	return "/" + filepath.ToSlash(relative), nil
}

func (session *ftpSession) makeDirectory(name string) (string, error) {
	resolved, err := session.resolvePath(name)
	if err != nil {
		return "", err
	}
	if err := os.MkdirAll(resolved, 0o755); err != nil {
		return "", err
	}
	return session.virtualPath(name)
}

func (session *ftpSession) changeDirectory(name string) error {
	resolved, err := session.resolvePath(name)
	if err != nil {
		return err
	}
	info, err := os.Stat(resolved)
	if err != nil {
		return err
	}
	if !info.IsDir() {
		return errors.New("FTP path is not a directory")
	}
	virtualPath, err := session.virtualPath(name)
	if err != nil {
		return err
	}
	session.workingDir = virtualPath
	return nil
}

func (session *ftpSession) store(name string) error {
	finalCandidate, err := session.resolvePath(name)
	if err != nil {
		_ = session.reply(550, "Invalid path")
		return err
	}
	if err := os.MkdirAll(filepath.Dir(finalCandidate), 0o755); err != nil {
		_ = session.reply(550, "Cannot create target folder")
		return err
	}
	temporary, err := os.CreateTemp(filepath.Dir(finalCandidate), "."+filepath.Base(finalCandidate)+"-*.part")
	if err != nil {
		_ = session.reply(550, "Cannot create target file")
		return err
	}
	temporaryPath := temporary.Name()
	keep := false
	defer func() {
		_ = temporary.Close()
		if !keep {
			_ = os.Remove(temporaryPath)
		}
	}()

	if err := session.reply(150, "Opening binary data connection"); err != nil {
		return err
	}
	dataConn, err := session.openDataConnection()
	if err != nil {
		_ = session.reply(425, "Cannot open data connection")
		return err
	}
	defer dataConn.Close()
	_ = dataConn.SetDeadline(time.Now().Add(ftpDataTimeout))
	started := time.Now()
	written, err := io.Copy(temporary, dataConn)
	if err != nil {
		_ = session.reply(426, "Transfer aborted")
		return err
	}
	if err := temporary.Sync(); err != nil {
		_ = session.reply(451, "File sync failed")
		return err
	}
	if err := temporary.Close(); err != nil {
		_ = session.reply(451, "File close failed")
		return err
	}
	transferKey := fmt.Sprintf("%016x", time.Now().UnixNano())
	finalPath := uniqueFinalPath(filepath.Dir(finalCandidate), filepath.Base(finalCandidate), transferKey)
	if err := os.Rename(temporaryPath, finalPath); err != nil {
		_ = session.reply(451, "File commit failed")
		return err
	}
	keep = true
	elapsed := time.Since(started)
	if elapsed < time.Millisecond {
		elapsed = time.Millisecond
	}
	rateKiB := float64(written) / elapsed.Seconds() / 1024
	session.server.report(fmt.Sprintf(
		"SAVED %s (%d bytes, FTP, %.2fs, %.0f KiB/s)",
		filepath.Base(finalPath), written, elapsed.Seconds(), rateKiB,
	))
	if session.server.Saved != nil {
		session.server.Saved(finalPath)
	}
	return session.reply(226, "Transfer complete")
}

func (session *ftpSession) sendListing(name string, detailed bool) error {
	if strings.TrimSpace(name) == "" || strings.HasPrefix(strings.TrimSpace(name), "-") {
		name = session.workingDir
	}
	target, err := session.resolvePath(name)
	if err != nil {
		_ = session.reply(550, "Invalid path")
		return err
	}
	info, err := os.Stat(target)
	if err != nil {
		_ = session.reply(550, "Path unavailable")
		return err
	}
	var entries []os.FileInfo
	if info.IsDir() {
		directoryEntries, readErr := os.ReadDir(target)
		if readErr != nil {
			_ = session.reply(550, "Cannot list directory")
			return readErr
		}
		for _, entry := range directoryEntries {
			entryInfo, infoErr := entry.Info()
			if infoErr != nil {
				continue
			}
			entries = append(entries, entryInfo)
		}
	} else {
		entries = []os.FileInfo{info}
	}
	if err := session.reply(150, "Opening data connection for directory list"); err != nil {
		return err
	}
	dataConn, err := session.openDataConnection()
	if err != nil {
		_ = session.reply(425, "Cannot open data connection")
		return err
	}
	_ = dataConn.SetDeadline(time.Now().Add(ftpDataTimeout))
	writer := bufio.NewWriter(dataConn)
	for _, entry := range entries {
		name := strings.NewReplacer("\r", "_", "\n", "_").Replace(entry.Name())
		line := name
		if detailed {
			kind := "-rw-r--r--"
			if entry.IsDir() {
				kind = "drwxr-xr-x"
			}
			line = fmt.Sprintf(
				"%s 1 owner group %12d %s %s",
				kind, entry.Size(), entry.ModTime().Format("Jan 02 15:04"), name,
			)
		}
		if _, err := fmt.Fprintf(writer, "%s\r\n", line); err != nil {
			_ = dataConn.Close()
			_ = session.reply(426, "Directory transfer aborted")
			return err
		}
	}
	if err := writer.Flush(); err != nil {
		_ = dataConn.Close()
		_ = session.reply(426, "Directory transfer aborted")
		return err
	}
	if err := dataConn.Close(); err != nil {
		_ = session.reply(426, "Directory transfer aborted")
		return err
	}
	return session.reply(226, "Directory send complete")
}
