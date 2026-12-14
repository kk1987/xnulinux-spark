// Minimal userspace NFSv3 server for the xnulinux macOS guest: shares the
// host directories listed in the exports file, bound to 192.168.77.1:12049.
package main

import (
	"flag"
	"log"
	"net"
	"os"
	"path/filepath"

	"github.com/go-git/go-billy/v5"
	"github.com/go-git/go-billy/v5/osfs"
	nfs "github.com/willscott/go-nfs"
)

func main() {
	home, _ := os.UserHomeDir()
	addr := flag.String("listen", "192.168.77.1:12049", "listen address")
	exportsPath := flag.String("exports", filepath.Join(home, ".config/xnu-nfsd/exports"),
		`exports file: one "name dir" (or just "dir") per line; the guest mounts each at ~/name`)
	guestUID := flag.Uint("guest-uid", 501, "guest uid that files owned by this server's uid are shown as")
	guestGID := flag.Uint("guest-gid", 20, "guest gid that files owned by this server's gid are shown as")
	handles := flag.String("handles", filepath.Join(home, ".local/state/xnu-nfsd/handles"), "file that keeps the file handles across restarts")
	flag.Parse()

	list, err := readExports(*exportsPath)
	if err != nil {
		log.Fatalf("xnu-nfsd: %v", err)
	}
	ids := idMap{
		hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()),
		guestUID: uint32(*guestUID), guestGID: uint32(*guestGID),
	}
	fss := map[string]billy.Filesystem{}
	for _, e := range list {
		fss[e.name] = newMappedFS(osfs.New(e.dir), e.dir, ids)
		log.Printf("xnu-nfsd: export /%s = %s", e.name, e.dir)
	}
	index, err := newIndexFS(list)
	if err != nil {
		log.Fatalf("xnu-nfsd: %v", err)
	}
	handler, err := newHandleHandler(fss, index, *handles)
	if err != nil {
		log.Fatalf("xnu-nfsd: handles: %v", err)
	}

	listener, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatalf("xnu-nfsd: listen %s: %v", *addr, err)
	}
	log.Printf("xnu-nfsd: serving %d exports on %s, uid %d<->%d, gid %d<->%d",
		len(list), *addr, ids.hostUID, ids.guestUID, ids.hostGID, ids.guestGID)
	if err := nfs.Serve(listener, handler); err != nil {
		log.Fatalf("xnu-nfsd: serve: %v", err)
	}
}
