// "Install Game Fixes": open once. Finds CrossOver, the bottle with Steam and the games, installs the DoomVK
// graphics fixes into ~/Library/Application Support/DoomVK Fixes and makes a Spotlight app per game.
// Afterwards the installer itself can go in the Trash. `--yes` runs without dialogs (prints instead).
import AppKit

let fm = FileManager.default
let home = fm.homeDirectoryForCurrentUser.path
let support = home + "/Library/Application Support/DoomVK Fixes"
let res = Bundle.main.resourcePath!
let headless = CommandLine.arguments.contains("--yes")

struct Game { let key, name, appid, folder, exe: String; let iconCropX: Double }
let games = [
  Game(key: "doom", name: "DOOM Eternal", appid: "782330", folder: "DOOMEternal", exe: "DOOMEternalx64vk.exe", iconCropX: 650),
  Game(key: "detroit", name: "Detroit Become Human", appid: "1222140", folder: "Detroit Become Human",
       exe: "DetroitBecomeHuman.exe", iconCropX: 1080),
]
struct Found { let game: Game; let bottle, winExe, macDir: String }

_ = NSApplication.shared
NSApp.setActivationPolicy(.regular)

@discardableResult func ask(_ title: String, _ text: String, _ buttons: [String] = ["OK"]) -> Bool {
  if headless { print("\(title)\n\(text)"); return true }
  let a = NSAlert()
  a.messageText = title
  a.informativeText = text
  buttons.forEach { a.addButton(withTitle: $0) }
  NSApp.activate(ignoringOtherApps: true)
  return a.runModal() == .alertFirstButtonReturn
}
func fail(_ text: String) -> Never { ask("Can't install the game fixes", text); exit(1) }

@discardableResult func run(_ exe: String, _ args: [String]) -> Int32 {
  let p = Process()
  p.executableURL = URL(fileURLWithPath: exe)
  p.arguments = args
  p.standardOutput = FileHandle.nullDevice
  p.standardError = FileHandle.nullDevice
  do { try p.run() } catch { return -1 }
  p.waitUntilExit()
  return p.terminationStatus
}
func shellQuote(_ s: String) -> String { "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'" }
func copy(_ from: String, _ to: String) throws {
  try? fm.removeItem(atPath: to + ".new")  // the old file stays until the new one is complete
  try fm.copyItem(atPath: from, toPath: to + ".new")
  guard rename(to + ".new", to) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
}

// MARK: keep the user's settings on an update

// KEY=VALUE lines of a .env file, without comments.
func envValues(_ text: String) -> [String: String] {
  var out: [String: String] = [:]
  for line in text.split(separator: "\n") where !line.hasPrefix("#") {
    guard let eq = line.firstIndex(of: "=") else { continue }
    let value = line[line.index(after: eq)...].prefix { $0 != "#" }
    out[line[..<eq].trimmingCharacters(in: .whitespaces)] = value.trimmingCharacters(in: .whitespaces)
  }
  return out
}
// The new version's file, with every value the user changed from the defaults they had (`base`) put back.
func mergeEnv(new: String, user: String, base: [String: String]) -> String {
  let mine = envValues(user).filter { base[$0.key] != $0.value }
  var left = mine
  var lines = new.components(separatedBy: "\n").map { line -> String in
    guard !line.hasPrefix("#"), let eq = line.firstIndex(of: "="), let v = left.removeValue(forKey: String(line[..<eq])) else { return line }
    let comment = line.firstIndex(of: "#").map { "  " + line[$0...] } ?? ""
    return line[...eq] + v + comment
  }
  if !left.isEmpty {
    if lines.last == "" { lines.removeLast() }
    lines += left.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" } + [""]
  }
  return lines.joined(separator: "\n")
}
// This game's lines of config.sh. A game that isn't found (say, its drive is unplugged) keeps the lines it had.
func gameConfig(_ g: Game, _ f: Found?, old: String) -> String {
  let k = g.key.uppercased()
  if let f { return "\(k)_BOTTLE=\(shellQuote(f.bottle))\n\(k)_EXE=\(shellQuote(f.winExe))\n\(k)_DIR=\(shellQuote(f.macDir))\n" }
  let had = old.components(separatedBy: "\n")
  guard had.contains(where: { $0.hasPrefix(k + "_EXE='") && $0 != k + "_EXE=''" }) else { return "" }
  let mine = had.filter { $0.hasPrefix(k + "_") }
  // v1.7 and older had one bottle for both games.
  let bottle = mine.contains { $0.hasPrefix(k + "_BOTTLE=") } ? [] : had.filter { $0.hasPrefix("BOTTLE=") }.map { k + "_" + $0 }
  return (bottle + mine).joined(separator: "\n") + "\n"
}
if CommandLine.arguments.contains("--self-test") {
  let v17 = "CX='/cx'\nBOTTLE='B 2'\nDOOM_EXE='I:\\d.exe'\nDETROIT_EXE=''\nDETROIT_DIR=''\n"
  precondition(gameConfig(games[0], nil, old: v17) == "DOOM_BOTTLE='B 2'\nDOOM_EXE='I:\\d.exe'\n")
  precondition(gameConfig(games[1], nil, old: v17) == "")
  let now = gameConfig(games[1], Found(game: games[1], bottle: "it's", winExe: "E", macDir: "/d"), old: v17)
  precondition(now == "DETROIT_BOTTLE='it'\\''s'\nDETROIT_EXE='E'\nDETROIT_DIR='/d'\n" && gameConfig(games[1], nil, old: now) == now)
  let new = "# HUD=9\nA=1  # one\nHUD=0\nFX=0\n", base = ["A": "1", "HUD": "0", "FX": "1", "GONE": "5"]
  precondition(mergeEnv(new: new, user: "A=1\nHUD=0\nFX=1\nGONE=5\n", base: base) == new)  // untouched: gets the new defaults
  precondition(mergeEnv(new: new, user: "A=2 # x\nHUD=1\nFX=1\n", base: base) == "# HUD=9\nA=2  # one\nHUD=1\nFX=0\n")
  precondition(mergeEnv(new: new, user: "HUD=0\nMINE=a=b\n", base: base) == new + "MINE=a=b\n")  // a setting they added
  print("installer self-test ok")
  exit(0)
}

// MARK: find CrossOver, the bottles and the games

var arm: Int32 = 0, armSize = MemoryLayout<Int32>.size
guard sysctlbyname("hw.optional.arm64", &arm, &armSize, nil, 0) == 0, arm == 1 else {
  fail("These fixes are made for Macs with Apple silicon (M1 or newer). This Mac has an Intel processor.")
}
guard let cxApp = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.codeweavers.CrossOver") else {
  fail("CrossOver isn't installed. These fixes work through CrossOver: install it, make a bottle with Steam, "
    + "install DOOM Eternal or Detroit: Become Human there, then open this installer again.")
}
let cx = cxApp.path + "/Contents/SharedSupport/CrossOver"
let wine = cx + "/bin/wine"

let bottlesDir = home + "/Library/Application Support/CrossOver/Bottles"

// Steam lists its library folders as Windows paths ("I:\\SteamLibrary"); the bottle's dosdevices map the drive letters.
func findGames(bottle name: String) -> [Found] {
  let bottle = bottlesDir + "/" + name
  let steam = bottle + "/drive_c/Program Files (x86)/Steam"
  guard let vdf = try? String(contentsOfFile: steam + "/steamapps/libraryfolders.vdf", encoding: .utf8) else { return [] }
  let pathRx = try! Regex(#""path"\s+"([^"]+)""#)
  let paths = vdf.matches(of: pathRx).compactMap { $0.output[1].substring }
    .map { String($0).replacingOccurrences(of: "\\\\", with: "\\") }
  var found: [Found] = []
  for win in paths where win.count >= 2 && win.dropFirst().first == ":" {
    let drive = URL(fileURLWithPath: bottle + "/dosdevices/" + win.prefix(2).lowercased()).resolvingSymlinksInPath().path
    let mac = drive + win.dropFirst(2).replacingOccurrences(of: "\\", with: "/")
    for g in games where !found.contains(where: { $0.game.key == g.key }) {
      let dir = mac + "/steamapps/common/" + g.folder
      if fm.fileExists(atPath: dir + "/" + g.exe) {
        found.append(Found(game: g, bottle: name, winExe: win + "\\steamapps\\common\\" + g.folder + "\\" + g.exe, macDir: dir))
      }
    }
  }
  return found
}
// The bottle with the most games comes first; a game only another bottle has is taken from there.
let bottles = ((try? fm.contentsOfDirectory(atPath: bottlesDir)) ?? []).sorted().map(findGames)
let found = games.compactMap { g in
  bottles.enumerated().sorted { ($1.element.count, $0.offset) < ($0.element.count, $1.offset) }
    .compactMap { $0.element.first { $0.game.key == g.key } }.first
}
guard !found.isEmpty else {
  fail("No CrossOver bottle with DOOM Eternal or Detroit: Become Human installed through Steam was found in \(bottlesDir).\n\n"
    + "If a game is on an external drive, connect it. If it's connected, check that this installer is allowed to use it in "
    + "System Settings → Privacy & Security → Files and Folders. Then open this installer again.")
}

let update = fm.fileExists(atPath: support + "/config.sh")
let list = found.map { "• \($0.game.name) (bottle \"\($0.bottle)\")" }.joined(separator: "\n")
let version = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?"
guard ask("Install the game fixes \(version)?", "Found:\n\(list)\n\n"
  + "This installs the graphics fixes and a Spotlight app for each game. Your games and saves are not changed, "
  + "except Detroit's graphics settings, which are set for a steady 60 fps."
  + (update ? "\n\nThis updates the fixes you already have. Settings you changed in doom.env and detroit.env are kept." : ""), ["Install", "Cancel"]) else { exit(0) }

// MARK: install the shim, settings and launcher

do {
  for d in ["", "/mvk", "/cx"] { try fm.createDirectory(atPath: support + d, withIntermediateDirectories: true) }
  try copy(res + "/play.zsh", support + "/play.zsh")
  for f in ["doom.env", "detroit.env"] {
    let to = support + "/" + f, new = try String(contentsOfFile: res + "/" + f, encoding: .utf8)
    // The defaults this user started from. v1.4 and older didn't save them; only Detroit's MetalFX default differed.
    var base = envValues(new)
    if let saved = try? String(contentsOfFile: to + ".default", encoding: .utf8) { base = envValues(saved) }
    else if f == "detroit.env" { base["DOOMVK_METALFX"] = "1" }
    let old = try? String(contentsOfFile: to, encoding: .utf8)
    try (old.map { mergeEnv(new: new, user: $0, base: base) } ?? new).write(toFile: to, atomically: true, encoding: .utf8)
    try new.write(toFile: to + ".default", atomically: true, encoding: .utf8)
  }
  // One shim build serves both MoltenVKs: it loads whichever libMoltenVK.dylib sits next to it.
  try copy(res + "/libDoomVK.dylib", support + "/mvk/libDoomVK.dylib")
  try copy(res + "/libMoltenVK.dylib", support + "/mvk/libMoltenVK.dylib")
  try copy(res + "/libDoomVK.dylib", support + "/cx/libDoomVK.dylib")
  try copy(cx + "/lib64/libMoltenVK.dylib", support + "/cx/libMoltenVK.dylib")
  let screen = NSScreen.main?.frame.size ?? CGSize(width: 1728, height: 1117)
  let old = (try? String(contentsOfFile: support + "/config.sh", encoding: .utf8)) ?? ""
  let config = """
    # Written by Install Game Fixes; open the installer again to redo it.
    CX=\(shellQuote(wine))
    SCREEN_W=\(Int(screen.width))
    SCREEN_H=\(Int(screen.height))

    """ + games.map { g in gameConfig(g, found.first { $0.game.key == g.key }, old: old) }.joined()
  try config.write(toFile: support + "/config.sh", atomically: true, encoding: .utf8)
} catch {
  fail("Copying the fixes failed: \(error.localizedDescription)\n\nCheck that your Mac has free space and CrossOver is up to date, then open this installer again.")
}

// Started outside Steam, the games need their Steam app id next to the exe.
for f in found where !fm.fileExists(atPath: f.macDir + "/steam_appid.txt") {
  try? f.game.appid.write(toFile: f.macDir + "/steam_appid.txt", atomically: true, encoding: .utf8)
}
// Retina mode off: the game window then fills the screen at the screen's own size (the tuned Detroit settings assume it).
// Only on the first install, so an update doesn't undo the user's own choice.
for bottle in Set(found.map(\.bottle)) where !update {
  let userReg = (try? String(contentsOfFile: bottlesDir + "/" + bottle + "/user.reg", encoding: .utf8)) ?? ""
  if userReg.contains("\"RetinaMode\"=\"n\"") { continue }
  run(wine, ["--bottle", bottle, "reg", "add", "HKCU\\Software\\Wine\\Mac Driver", "/v", "RetinaMode", "/d", "n", "/f"])
}

// MARK: the Spotlight apps

// A 1024px icon: a square crop of Steam's wide art in macOS's rounded-square shape, the game's logo on a dark fade.
// (Full-bleed square icons get put in a grey frame by macOS 26.)
func makeIcon(_ f: Found, to icns: String) {
  let g = f.game, art = bottlesDir + "/" + f.bottle + "/drive_c/Program Files (x86)/Steam/appcache/librarycache/" + g.appid
  func load(_ p: String) -> CGImage? {
    NSImage(contentsOfFile: p)?.cgImage(forProposedRect: nil, context: nil, hints: nil)
  }
  guard let hero = load(art + "/library_hero.jpg"), let logo = load(art + "/logo.png") else { return }
  let side = Double(hero.height)
  guard let crop = hero.cropping(to: CGRect(x: min(g.iconCropX, Double(hero.width) - side), y: 0, width: side, height: side))
  else { return }
  let cs = CGColorSpaceCreateDeviceRGB()
  guard let ctx = CGContext(data: nil, width: 1024, height: 1024, bitsPerComponent: 8, bytesPerRow: 0, space: cs,
                            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return }
  ctx.interpolationQuality = .high
  let box = CGRect(x: 100, y: 100, width: 824, height: 824)  // Apple's icon grid: 824px shape, 185px corners
  ctx.addPath(CGPath(roundedRect: box, cornerWidth: 185, cornerHeight: 185, transform: nil))
  ctx.clip()
  ctx.draw(crop, in: box)
  let fade = CGGradient(colorsSpace: cs, colors: [CGColor(gray: 0, alpha: 0.85), CGColor(gray: 0, alpha: 0)] as CFArray,
                        locations: [0, 1])!
  ctx.drawLinearGradient(fade, start: CGPoint(x: 0, y: 100), end: CGPoint(x: 0, y: 520), options: [])
  let w = 700.0, h = w * Double(logo.height) / Double(logo.width)
  ctx.draw(logo, in: CGRect(x: 512 - w / 2, y: 120, width: w, height: h))
  guard let img = ctx.makeImage(), let png = NSBitmapImageRep(cgImage: img).representation(using: .png, properties: [:])
  else { return }
  let set = NSTemporaryDirectory() + "doomvk-\(g.key).iconset"
  try? fm.removeItem(atPath: set)
  try? fm.createDirectory(atPath: set, withIntermediateDirectories: true)
  let big = set + "/icon_512x512@2x.png"
  try? png.write(to: URL(fileURLWithPath: big))
  for s in [16, 32, 128, 256, 512] {
    run("/usr/bin/sips", ["-z", "\(s)", "\(s)", big, "--out", set + "/icon_\(s)x\(s).png"])
    if s < 512 { run("/usr/bin/sips", ["-z", "\(2 * s)", "\(2 * s)", big, "--out", set + "/icon_\(s)x\(s)@2x.png"]) }
  }
  run("/usr/bin/iconutil", ["-c", "icns", set, "-o", icns])
  try? fm.removeItem(atPath: set)
}

var made: [String] = []
for f in found {
  let g = f.game, app = home + "/Applications/\(g.name).app", c = app + "/Contents"
  do {
    try? fm.removeItem(atPath: app)
    try fm.createDirectory(atPath: c + "/MacOS", withIntermediateDirectories: true)
    try fm.createDirectory(atPath: c + "/Resources", withIntermediateDirectories: true)
    try fm.copyItem(atPath: res + "/stub", toPath: c + "/MacOS/launch")
    try "exec /bin/zsh \(shellQuote(support + "/play.zsh")) \(g.key)\n"
      .write(toFile: c + "/Resources/run", atomically: true, encoding: .utf8)
    makeIcon(f, to: c + "/Resources/icon.icns")
    let plist: [String: Any] = [
      "CFBundleName": g.name, "CFBundleDisplayName": g.name, "CFBundleIdentifier": "local.doomvk.\(g.key)",
      "CFBundleExecutable": "launch", "CFBundleIconFile": "icon", "CFBundlePackageType": "APPL",
      "CFBundleShortVersionString": "1.0", "LSApplicationCategoryType": "public.app-category.games",
      "LSUIElement": true,  // no Dock icon of its own: the game has one
      // Wine games ask for these; without the texts macOS kills the game instead of asking.
      "NSMicrophoneUsageDescription": "The game (through Wine) is asking for the microphone, e.g. for voice chat.",
      "NSCameraUsageDescription": "The game (through Wine) is asking for the camera.",
      "NSAppleEventsUsageDescription": "Presses OK on the game's \"graphics card not supported\" box.",
    ]
    try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
      .write(to: URL(fileURLWithPath: c + "/Info.plist"))
    run("/usr/bin/codesign", ["-s", "-", "--force", app])
    run("/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister",
        ["-f", app])
    made.append(g.name)
  } catch {
    fail("Making the \(g.name) app failed: \(error.localizedDescription)")
  }
}

var done = "Open " + made.joined(separator: " or ") + " from Spotlight or the Apps view. The game window may open behind "
  + "other windows: click it in the Dock.\n\nYou can now move this installer to the Trash."
if made.contains("Detroit Become Human") {
  done += "\n\nDetroit: the first time, macOS asks to let it control System Events and for Accessibility. Allow both, "
    + "and it presses OK on the \"graphics card not supported\" box for you."
}
ask("Game fixes installed", done)
