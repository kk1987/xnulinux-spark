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
	flag.Parse()

	listener, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatalf("xnu-nfsd: listen %s: %v", *addr, err)
	}
	log.Printf("xnu-nfsd: serving %s on %s", *root, *addr)

	fs := osfs.New(*root)
	handler := nfshelper.NewNullAuthHandler(fs)
	cache := nfshelper.NewCachingHandler(handler, 4096)
	if err := nfs.Serve(listener, cache); err != nil {
		log.Fatalf("xnu-nfsd: serve: %v", err)
	}
}
