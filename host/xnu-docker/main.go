// xnu-docker lets the hosted macOS use the Linux host's Docker as if it ran on the Mac.
//
//	xnu-docker host    on Linux: the Docker API on 192.168.77.1:2375 and a relay to published ports on :3245,
//	                   both for the guest only
//	xnu-docker guest   on macOS: ~/.docker/run/docker.sock, and every TCP port a container publishes on localhost
//
// Whoever can reach the Docker API is root on the host; the listeners take connections from 192.168.77.77 only, which
// means every program in the guest.
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
)

const (
	hostAddr  = "192.168.77.1"
	guestAddr = "192.168.77.77"
	apiPort   = "2375"
	relayPort = "3245"
	hostSock  = "/run/docker.sock"
)

func main() {
	log.SetFlags(0)
	var err error
	switch {
	case len(os.Args) == 2 && os.Args[1] == "host":
		err = runHost()
	case len(os.Args) == 2 && os.Args[1] == "guest":
		err = runGuest()
	default:
		err = errors.New("usage: xnu-docker host|guest")
	}
	log.Fatal(err)
}

// ---- both sides

// pipe copies both ways and passes each side's end of input on, which `docker run -i` and `docker load` depend on.
func pipe(a, b net.Conn) {
	defer a.Close()
	defer b.Close()
	done := make(chan struct{}, 2)
	one := func(dst, src net.Conn) {
		_, err := io.Copy(dst, src)
		if c, ok := dst.(interface{ CloseWrite() error }); ok && err == nil {
			c.CloseWrite()
		} else {
			a.Close()
			b.Close()
		}
		done <- struct{}{}
	}
	go one(a, b)
	go one(b, a)
	<-done
	<-done
}

func serve(l net.Listener, handle func(net.Conn)) error {
	for {
		c, err := l.Accept()
		if errors.Is(err, net.ErrClosed) {
			return err
		}
		if err != nil {
			log.Printf("accept on %s: %v", l.Addr(), err)
			time.Sleep(100 * time.Millisecond)
			continue
		}
		go handle(c)
	}
}

// docker is an HTTP client for the Docker API behind dial.
func docker(dial func(context.Context) (net.Conn, error)) *http.Client {
	return &http.Client{Transport: &http.Transport{
		DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) { return dial(ctx) },
	}}
}

// published returns the TCP ports running containers publish, each with an address of the host it is reachable on.
func published(ctx context.Context, c *http.Client) (map[int]string, error) {
	ctx, cancel := context.WithTimeout(ctx, 10*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, "GET", "http://docker/containers/json", nil)
	if err != nil {
		return nil, err
	}
	resp, err := c.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("docker: %s", resp.Status)
	}
	var list []struct {
		Ports []struct {
			IP         string
			PublicPort int
			Type       string
		}
	}
	if err := json.NewDecoder(resp.Body).Decode(&list); err != nil {
		return nil, err
	}
	ports := map[int]string{}
	for _, ct := range list {
		for _, p := range ct.Ports {
			if p.PublicPort == 0 || p.Type != "tcp" {
				continue
			}
			ip, err := netip.ParseAddr(p.IP)
			if err != nil {
				continue
			}
			addr := ip.String()
			if ip.IsUnspecified() {
				addr = "127.0.0.1"
				if ip.Is6() {
					addr = "::1"
				}
			}
			// IPv4 first: a port published on both is the same port
			if old, ok := ports[p.PublicPort]; !ok || strings.Contains(old, ":") {
				ports[p.PublicPort] = addr
			}
		}
	}
	return ports, nil
}

// ---- Linux

func fromGuest(handle func(net.Conn)) func(net.Conn) {
	return func(c net.Conn) {
		if a, ok := c.RemoteAddr().(*net.TCPAddr); !ok || a.IP.String() != guestAddr {
			c.Close()
			return
		}
		handle(c)
	}
}

func runHost() error {
	lc := net.ListenConfig{Control: freebind} // xnu0 is only there while macOS runs
	api, err := lc.Listen(context.Background(), "tcp4", net.JoinHostPort(hostAddr, apiPort))
	if err != nil {
		return err
	}
	relay, err := lc.Listen(context.Background(), "tcp4", net.JoinHostPort(hostAddr, relayPort))
	if err != nil {
		return err
	}
	dial := func(ctx context.Context) (net.Conn, error) { return (&net.Dialer{}).DialContext(ctx, "unix", hostSock) }
	client := docker(dial)
	go serve(relay, fromGuest(func(c net.Conn) { relayPortTo(c, client) }))
	return serve(api, fromGuest(func(c net.Conn) {
		d, err := dial(context.Background())
		if err != nil {
			log.Print(err)
			c.Close()
			return
		}
		pipe(c, d)
	}))
}

// relayPortTo reads a port number and a newline, and connects the caller to that port if a container publishes it.
// Going through here also reaches ports published on the host's 127.0.0.1 alone.
func relayPortTo(c net.Conn, client *http.Client) {
	c.SetReadDeadline(time.Now().Add(5 * time.Second))
	// byte by byte: what follows the newline is the connection's own data
	var line []byte
	for b := make([]byte, 1); len(line) < 6; {
		if _, err := io.ReadFull(c, b); err != nil {
			c.Close()
			return
		}
		if b[0] == '\n' {
			break
		}
		line = append(line, b[0])
	}
	c.SetReadDeadline(time.Time{})
	port, err := strconv.Atoi(string(line))
	if err == nil {
		var ports map[int]string
		if ports, err = published(context.Background(), client); err == nil {
			addr, ok := ports[port]
			if !ok {
				c.Close()
				return
			}
			var d net.Conn
			if d, err = net.DialTimeout("tcp", net.JoinHostPort(addr, strconv.Itoa(port)), 5*time.Second); err == nil {
				pipe(c, d)
				return
			}
		}
	}
	log.Printf("port %q: %v", line, err)
	c.Close()
}

// ---- macOS

func dialAPI(ctx context.Context) (net.Conn, error) {
	return (&net.Dialer{Timeout: 5 * time.Second}).DialContext(ctx, "tcp4", net.JoinHostPort(hostAddr, apiPort))
}

func runGuest() error {
	home, err := os.UserHomeDir()
	if err != nil {
		return err
	}
	sock := filepath.Join(home, ".docker/run/docker.sock")
	if err := os.MkdirAll(filepath.Dir(sock), 0o700); err != nil {
		return err
	}
	os.Remove(sock)
	l, err := net.Listen("unix", sock)
	if err != nil {
		return err
	}
	if err := os.Chmod(sock, 0o600); err != nil {
		return err
	}
	go serve(l, func(c net.Conn) {
		d, err := dialAPI(context.Background())
		if err != nil {
			log.Print(err)
			c.Close()
			return
		}
		pipe(c, d)
	})

	client := docker(dialAPI)
	open := map[int][]net.Listener{}
	failed := map[int]bool{}
	last := ""
	for {
		err := follow(client, func(ports map[int]string) { forward(ports, open, failed) })
		if err != nil && err.Error() != last {
			last = err.Error()
			log.Printf("docker: %v; trying again", err)
		}
		time.Sleep(2 * time.Second)
	}
}

// follow calls update with the published ports now and after every container start or stop, until the API goes away.
func follow(client *http.Client, update func(map[int]string)) error {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	filter := `{"type":["container"],"event":["start","die","pause","unpause"]}`
	req, err := http.NewRequestWithContext(ctx, "GET", "http://docker/events", nil)
	if err != nil {
		return err
	}
	q := req.URL.Query()
	q.Set("filters", filter)
	req.URL.RawQuery = q.Encode()
	resp, err := client.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("events: %s", resp.Status)
	}
	events, ended := make(chan struct{}, 1), make(chan error, 1)
	go func() {
		s := bufio.NewScanner(resp.Body)
		s.Buffer(nil, 1<<20)
		for s.Scan() {
			select {
			case events <- struct{}{}:
			default:
			}
		}
		ended <- fmt.Errorf("the event stream ended: %v", s.Err())
	}()
	for {
		ports, err := published(ctx, client)
		if err != nil {
			return err
		}
		update(ports)
		select {
		case <-events:
		case <-time.After(30 * time.Second): // a port another program held may be free now
		case err := <-ended:
			return err
		}
	}
}

func forward(ports map[int]string, open map[int][]net.Listener, failed map[int]bool) {
	for port, ls := range open {
		if _, ok := ports[port]; !ok {
			for _, l := range ls {
				l.Close()
			}
			delete(open, port)
			log.Printf("localhost:%d closed", port)
		}
	}
	for port := range failed {
		if _, ok := ports[port]; !ok {
			delete(failed, port)
		}
	}
	var wanted []int
	for port := range ports {
		if open[port] == nil {
			wanted = append(wanted, port)
		}
	}
	sort.Ints(wanted)
	for _, port := range wanted {
		ls, err := listen(port)
		if err != nil {
			if !failed[port] {
				log.Printf("localhost:%d not forwarded: %v", port, err)
			}
			failed[port] = true
			continue
		}
		delete(failed, port)
		open[port] = ls
		log.Printf("localhost:%d open", port)
		for _, l := range ls {
			go serve(l, func(c net.Conn) { toHost(c, port) })
		}
	}
}

// listen opens port on both loopback addresses. macOS lets an ordinary user have a port below 1024 only on all
// addresses at once; toHost turns away whoever isn't local then.
func listen(port int) ([]net.Listener, error) {
	p := strconv.Itoa(port)
	if port < 1024 {
		l, err := net.Listen("tcp", ":"+p)
		return []net.Listener{l}, err
	}
	v4, err := net.Listen("tcp4", "127.0.0.1:"+p)
	if err != nil {
		return nil, err
	}
	v6, err := net.Listen("tcp6", "[::1]:"+p)
	if err != nil {
		v4.Close()
		return nil, err
	}
	return []net.Listener{v4, v6}, nil
}

func toHost(c net.Conn, port int) {
	if a, ok := c.RemoteAddr().(*net.TCPAddr); !ok || !a.IP.IsLoopback() {
		c.Close()
		return
	}
	d, err := net.DialTimeout("tcp4", net.JoinHostPort(hostAddr, relayPort), 5*time.Second)
	if err != nil {
		log.Print(err)
		c.Close()
		return
	}
	if _, err := fmt.Fprintf(d, "%d\n", port); err != nil {
		c.Close()
		d.Close()
		return
	}
	pipe(c, d)
}
