// xnu-sidebar-relink [--check] SFL4 MNT
//
// Finder's sidebar refuses drops on an item that is a symlink to a folder on a nobrowse volume (the host shares:
// ~/Downloads -> /private/var/xnu-host-shares/Downloads), though the folder itself takes them. Give every sidebar item
// whose bookmark names such a symlink (one into MNT) a bookmark of the symlink's target instead.
// SFL4 is the favorites list, ~/Library/Application Support/com.apple.sharedfilelist/
// com.apple.LSSharedFileList.FavoriteItems.sfl4; sharedfilelistd must not be running while it is rewritten (it would
// write its own copy back), and Finder must be restarted after. --check only prints how many items would change.
// Build in the guest: swiftc -O -o /usr/local/bin/xnu-sidebar-relink xnu-sidebar-relink.swift
import Foundation

var args = Array(CommandLine.arguments.dropFirst())
let check = args.first == "--check"
if check { args.removeFirst() }
guard args.count == 2 else {
    FileHandle.standardError.write("usage: xnu-sidebar-relink [--check] SFL4 MNT\n".data(using: .utf8)!)
    exit(2)
}
let sfl = URL(fileURLWithPath: args[0])
let mnt = args[1].hasSuffix("/") ? args[1] : args[1] + "/"

let un = try NSKeyedUnarchiver(forReadingFrom: try Data(contentsOf: sfl))
un.requiresSecureCoding = false
guard let root = (un.decodeObject(forKey: NSKeyedArchiveRootObjectKey) as? NSDictionary)?.mutableCopy() as? NSMutableDictionary,
      let items = (root["items"] as? NSArray)?.mutableCopy() as? NSMutableArray else {
    FileHandle.standardError.write("xnu-sidebar-relink: \(sfl.path) has no items list\n".data(using: .utf8)!)
    exit(1)
}

var changed = 0
for i in 0..<items.count {
    guard let item = (items[i] as? NSDictionary)?.mutableCopy() as? NSMutableDictionary,
          let bookmark = item["Bookmark"] as? Data,
          let path = URL.resourceValues(forKeys: [.pathKey], fromBookmarkData: bookmark)?.path,
          let link = try? FileManager.default.destinationOfSymbolicLink(atPath: path),
          link.hasPrefix(mnt) else { continue }
    print("\(path) -> \(link)")
    changed += 1
    if check { continue }
    item["Bookmark"] = try URL(fileURLWithPath: link).bookmarkData()
    items[i] = item
}
if !check && changed > 0 {
    root["items"] = items
    try NSKeyedArchiver.archivedData(withRootObject: root, requiringSecureCoding: false).write(to: sfl, options: .atomic)
}
print("\(changed) item(s)\(check ? " to relink" : " relinked")")
