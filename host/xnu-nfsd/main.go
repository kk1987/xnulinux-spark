// Minimal userspace NFSv3 server bound strictly to 192.168.77.1:12049 for xnulinux macOS guest.
package main

import (
	"flag"
	"log"
	"net"
	"os"
	"path/filepath"

	"github.com/go-git/go-billy/v5/osfs"
	nfs "github.com/willscott/go-nfs"
	nfshelper "github.com/willscott/go-nfs/helpers"
)

func main() {
	addr := flag.String("listen", "192.168.77.1:12049", "listen address")
	home, _ := os.UserHomeDir()
	root := flag.String("root", filepath.Join(home, "code"), "directory to export")
	guestUID := flag.Uint("guest-uid", 501, "guest uid that files owned by this server's uid are shown as")
	guestGID := flag.Uint("guest-gid", 20, "guest gid that files owned by this server's gid are shown as")
	handles := flag.String("handles", filepath.Join(home, ".local/state/xnu-nfsd/handles"), "file that keeps the file handles across restarts")
	flag.Parse()

	listener, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatalf("xnu-nfsd: listen %s: %v", *addr, err)
	}
	ids := idMap{
		hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()),
		guestUID: uint32(*guestUID), guestGID: uint32(*guestGID),
	}
	log.Printf("xnu-nfsd: serving %s on %s, uid %d<->%d, gid %d<->%d",
		*root, *addr, ids.hostUID, ids.guestUID, ids.hostGID, ids.guestGID)

	fs := newMappedFS(osfs.New(*root), *root, ids)
	handler, err := newHandleHandler(nfshelper.NewNullAuthHandler(fs), fs, *root, *handles)
	if err != nil {
		log.Fatalf("xnu-nfsd: handles: %v", err)
	}
	if err := nfs.Serve(listener, handler); err != nil {
		log.Fatalf("xnu-nfsd: serve: %v", err)
	}
}
