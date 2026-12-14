package main

import (
	"os"
	"path/filepath"
	"syscall"
	"time"

	securejoin "github.com/cyphar/filepath-securejoin"
	"github.com/go-git/go-billy/v5"
)

// idMap swaps this server's uid/gid with the guest user's, so the guest
// sees its own files as its own (git refuses "dubious ownership"
// otherwise) and a chown back to the guest user lands on the host user.
type idMap struct {
	hostUID, hostGID   uint32
	guestUID, guestGID uint32
}

func (m idMap) toGuest(uid, gid uint32) (uint32, uint32) {
	if uid == m.hostUID {
		uid = m.guestUID
	}
	if gid == m.hostGID {
		gid = m.guestGID
	}
	return uid, gid
}

func (m idMap) toHost(uid, gid int) (int, int) {
	if uid == int(m.guestUID) {
		uid = int(m.hostUID)
	}
	if gid == int(m.guestGID) {
		gid = int(m.hostGID)
	}
	return uid, gid
}

// mappedInfo reports a stat with the owner translated by idMap. go-nfs
// reads the owner from Sys().(*syscall.Stat_t).
type mappedInfo struct {
	os.FileInfo
	st *syscall.Stat_t
}

func (i mappedInfo) Sys() any { return i.st }

// mappedFS wraps the exported tree. Besides the owner mapping it supplies
// billy.Change, which osfs's chroot lacks: without it go-nfs answers every
// SETATTR of mode, owner or times with NOTSUPP, so chmod and touch -t fail
// in the guest.
type mappedFS struct {
	billy.Filesystem
	root string
	ids  idMap
}

func newMappedFS(fs billy.Filesystem, root string, ids idMap) *mappedFS {
	return &mappedFS{Filesystem: fs, root: root, ids: ids}
}

func (fs *mappedFS) mapInfo(fi os.FileInfo) os.FileInfo {
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok {
		return fi
	}
	c := *st
	c.Uid, c.Gid = fs.ids.toGuest(st.Uid, st.Gid)
	return mappedInfo{FileInfo: fi, st: &c}
}

func (fs *mappedFS) Stat(name string) (os.FileInfo, error) {
	fi, err := fs.Filesystem.Stat(name)
	if err != nil {
		return nil, err
	}
	return fs.mapInfo(fi), nil
}

func (fs *mappedFS) Lstat(name string) (os.FileInfo, error) {
	fi, err := fs.Filesystem.Lstat(name)
	if err != nil {
		return nil, err
	}
	return fs.mapInfo(fi), nil
}

func (fs *mappedFS) ReadDir(name string) ([]os.FileInfo, error) {
	list, err := fs.Filesystem.ReadDir(name)
	for i, fi := range list {
		list[i] = fs.mapInfo(fi)
	}
	return list, err
}

func (fs *mappedFS) Chroot(name string) (billy.Filesystem, error) {
	sub, err := fs.Filesystem.Chroot(name)
	if err != nil {
		return nil, err
	}
	return newMappedFS(sub, fs.Join(fs.root, name), fs.ids), nil
}

// resolve gives the host path of name, following symlinks only inside root.
func (fs *mappedFS) resolve(name string) (string, error) {
	return securejoin.SecureJoin(fs.root, name)
}

// resolveNoFollow resolves name's parent like resolve, but keeps the last
// component as is, for calls that act on a symlink itself.
func (fs *mappedFS) resolveNoFollow(name string) (string, error) {
	clean := filepath.Clean("/" + name)
	if clean == "/" {
		return fs.root, nil
	}
	dir, err := fs.resolve(filepath.Dir(clean))
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, filepath.Base(clean)), nil
}

func (fs *mappedFS) Chmod(name string, mode os.FileMode) error {
	p, err := fs.resolve(name)
	if err != nil {
		return err
	}
	return os.Chmod(p, mode)
}

func (fs *mappedFS) Lchown(name string, uid, gid int) error {
	p, err := fs.resolveNoFollow(name)
	if err != nil {
		return err
	}
	uid, gid = fs.ids.toHost(uid, gid)
	return os.Lchown(p, uid, gid)
}

func (fs *mappedFS) Chown(name string, uid, gid int) error {
	p, err := fs.resolve(name)
	if err != nil {
		return err
	}
	uid, gid = fs.ids.toHost(uid, gid)
	return os.Chown(p, uid, gid)
}

func (fs *mappedFS) Chtimes(name string, atime, mtime time.Time) error {
	p, err := fs.resolve(name)
	if err != nil {
		return err
	}
	return os.Chtimes(p, atime, mtime)
}

var _ billy.Change = (*mappedFS)(nil)
