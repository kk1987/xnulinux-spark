package main

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"io"
	"io/fs"
	"log"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"github.com/go-git/go-billy/v5"
	lru "github.com/hashicorp/golang-lru/v2"
	nfs "github.com/willscott/go-nfs"
)

// handleHandler replaces go-nfs's CachingHandler. That one hands out
// random handles from a 4096-entry LRU, so a git status over a tree with
// more files than that evicts the handles the guest still holds (.git,
// .git/objects/pack), and a restart of the server loses all of them:
// both show up in the guest as "Stale NFS file handle".
//
// Here a handle is the first 16 bytes of SHA-256 of the file's path, kept
// in a map that is never evicted, and every path is appended to a file
// that is read back at start, so handles stay valid across restarts.
type handleHandler struct {
	nfs.Handler
	fs   billy.Filesystem
	root string

	mu    sync.RWMutex
	paths map[[16]byte]string
	log   *os.File

	verifiers *lru.Cache[uint64, []fs.FileInfo]
}

const handleSize = 16

func handleOf(p string) [16]byte {
	sum := sha256.Sum256([]byte(p))
	var h [16]byte
	copy(h[:], sum[:handleSize])
	return h
}

func joinPath(path []string) string {
	var parts []string
	for _, p := range path {
		if p != "" && p != "." && p != "/" {
			parts = append(parts, p)
		}
	}
	return strings.Join(parts, "/")
}

// newHandleHandler loads the paths in logPath, keeps those that still
// exist under root, rewrites the file with them and appends to it from
// then on. Paths are NUL-separated, since a path can't contain NUL.
func newHandleHandler(h nfs.Handler, fsys billy.Filesystem, root, logPath string) (*handleHandler, error) {
	c := &handleHandler{Handler: h, fs: fsys, root: root, paths: map[[16]byte]string{}}
	c.verifiers, _ = lru.New[uint64, []fs.FileInfo](1024)
	c.paths[handleOf("")] = ""

	if err := os.MkdirAll(filepath.Dir(logPath), 0o700); err != nil {
		return nil, err
	}
	if f, err := os.Open(logPath); err == nil {
		r := bufio.NewReaderSize(f, 1<<20)
		for {
			p, err := r.ReadString(0)
			if err == io.EOF {
				break
			}
			if err != nil {
				f.Close()
				return nil, err
			}
			p = strings.TrimSuffix(p, "\x00")
			if _, err := os.Lstat(filepath.Join(root, p)); err == nil {
				c.paths[handleOf(p)] = p
			}
		}
		f.Close()
	}

	tmp := logPath + ".tmp"
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return nil, err
	}
	w := bufio.NewWriterSize(f, 1<<20)
	for _, p := range c.paths {
		if p != "" {
			w.WriteString(p)
			w.WriteByte(0)
		}
	}
	if err := w.Flush(); err != nil {
		f.Close()
		return nil, err
	}
	if err := f.Close(); err != nil {
		return nil, err
	}
	if err := os.Rename(tmp, logPath); err != nil {
		return nil, err
	}
	c.log, err = os.OpenFile(logPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	log.Printf("xnu-nfsd: %d file handles from %s", len(c.paths), logPath)
	return c, nil
}

func (c *handleHandler) ToHandle(_ billy.Filesystem, path []string) []byte {
	p := joinPath(path)
	h := handleOf(p)
	c.mu.RLock()
	_, ok := c.paths[h]
	c.mu.RUnlock()
	if !ok {
		c.mu.Lock()
		if _, ok := c.paths[h]; !ok {
			c.paths[h] = p
			var b bytes.Buffer
			b.WriteString(p)
			b.WriteByte(0)
			if _, err := c.log.Write(b.Bytes()); err != nil {
				log.Printf("xnu-nfsd: handle log: %v", err)
			}
		}
		c.mu.Unlock()
	}
	return h[:]
}

func (c *handleHandler) FromHandle(fh []byte) (billy.Filesystem, []string, error) {
	stale := &nfs.NFSStatusError{NFSStatus: nfs.NFSStatusStale}
	if len(fh) != handleSize {
		return nil, nil, stale
	}
	var h [16]byte
	copy(h[:], fh)
	c.mu.RLock()
	p, ok := c.paths[h]
	c.mu.RUnlock()
	if !ok {
		return nil, nil, stale
	}
	if _, err := os.Lstat(filepath.Join(c.root, p)); os.IsNotExist(err) {
		return nil, nil, stale
	}
	if p == "" {
		return c.fs, []string{}, nil
	}
	return c.fs, strings.Split(p, "/"), nil
}

// InvalidateHandle forgets a removed or renamed path. The log keeps it
// until the next start, which drops paths that no longer exist.
func (c *handleHandler) InvalidateHandle(_ billy.Filesystem, fh []byte) error {
	if len(fh) != handleSize {
		return nil
	}
	var h [16]byte
	copy(h[:], fh)
	if h == handleOf("") {
		return nil
	}
	c.mu.Lock()
	delete(c.paths, h)
	c.mu.Unlock()
	return nil
}

// HandleLimit only sizes READDIR replies in go-nfs (half of it is the
// most entries per reply); there is no limit on handles.
func (c *handleHandler) HandleLimit() int { return 1 << 20 }

// VerifierFor and DataForVerifier keep directory listings for READDIR
// continuations, as go-nfs's CachingHandler does.
func (c *handleHandler) VerifierFor(path string, contents []fs.FileInfo) uint64 {
	s := sha256.New()
	s.Write([]byte(path))
	s.Write([]byte{0})
	for _, fi := range contents {
		s.Write([]byte(fi.Name()))
		s.Write([]byte{0})
	}
	sum := s.Sum(nil)
	var v uint64
	for _, b := range sum[:8] {
		v = v<<8 | uint64(b)
	}
	c.verifiers.Add(v, contents)
	return v
}

func (c *handleHandler) DataForVerifier(_ string, v uint64) []fs.FileInfo {
	if contents, ok := c.verifiers.Get(v); ok {
		return contents
	}
	return nil
}

var _ nfs.CachingHandler = (*handleHandler)(nil)
