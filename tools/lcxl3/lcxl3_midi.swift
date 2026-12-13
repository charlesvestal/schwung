// lcxl3_midi -- the Launch Control XL 3's DAW port on a Mac, two ways:
//
//   lcxl3_midi bridge   hex lines on stdin go to the LCXL3; what it sends comes
//                       back as hex lines on stdout (desk_test.mjs uses this)
//   lcxl3_midi relay    pass MIDI both ways between the LCXL3 and Move's USB-C
//                       "Ableton Move ... Standalone Port", for when Move's
//                       USB-A port cannot talk to the LCXL3 directly
//
// Build: swiftc -O -o lcxl3_midi lcxl3_midi.swift
// Leaving either mode takes the LCXL3 out of DAW mode.
import CoreMIDI
import Foundation

setvbuf(stdout, nil, _IOLBF, 0)
let mode = CommandLine.arguments.dropFirst().first ?? ""
guard mode == "bridge" || mode == "relay" else { print("usage: lcxl3_midi bridge|relay"); exit(2) }

func name(_ o: MIDIObjectRef) -> String {
    var r: Unmanaged<CFString>?
    return MIDIObjectGetStringProperty(o, kMIDIPropertyDisplayName, &r) == noErr ? (r!.takeRetainedValue() as String) : ""
}
let sources = (0..<MIDIGetNumberOfSources()).map { MIDIGetSource($0) }
let dests = (0..<MIDIGetNumberOfDestinations()).map { MIDIGetDestination($0) }
func fail(_ s: String) -> Never { FileHandle.standardError.write((s + "\n").data(using: .utf8)!); exit(1) }
guard let lcIn = dests.first(where: { name($0).hasPrefix("LCXL3") && name($0).hasSuffix("DAW In") }),
      let lcOut = sources.first(where: { name($0).hasPrefix("LCXL3") && name($0).hasSuffix("DAW Out") })
else { fail("LCXL3 DAW port not found") }

var client = MIDIClientRef(), outPort = MIDIPortRef(), inPort = MIDIPortRef()
MIDIClientCreateWithBlock("lcxl3_midi" as CFString, &client, nil)
MIDIOutputPortCreate(client, "out" as CFString, &outPort)

func send(_ bytes: [UInt8], to dst: MIDIEndpointRef) {
    guard !bytes.isEmpty else { return }
    let size = bytes.count + 64
    var buf = [UInt8](repeating: 0, count: size)
    buf.withUnsafeMutableBytes { raw in
        let list = raw.baseAddress!.assumingMemoryBound(to: MIDIPacketList.self)
        let p = MIDIPacketListInit(list)
        _ = MIDIPacketListAdd(list, size, p, 0, bytes.count, bytes)
        MIDISend(outPort, dst, list)
    }
}
func packets(_ list: UnsafePointer<MIDIPacketList>) -> [[UInt8]] {
    var out: [[UInt8]] = []
    for p in list.unsafeSequence() {
        let n = Int(p.pointee.length)
        let base = UnsafeRawPointer(p).advanced(by: MemoryLayout<MIDIPacket>.offset(of: \MIDIPacket.data)!)
        out.append([UInt8](UnsafeRawBufferPointer(start: base, count: n)))
    }
    return out
}

let q = DispatchQueue(label: "lcxl3")
func quit() -> Never { send([0x9F, 0x0C, 0x00], to: lcIn); usleep(100_000); exit(0) }
signal(SIGINT, SIG_IGN); signal(SIGTERM, SIG_IGN)
var signals: [DispatchSourceSignal] = []
for s in [SIGINT, SIGTERM] {
    let d = DispatchSource.makeSignalSource(signal: s, queue: q)
    d.setEventHandler { quit() }
    d.resume(); signals.append(d)
}

if mode == "bridge" {
    MIDIInputPortCreateWithBlock(client, "in" as CFString, &inPort) { list, _ in
        for p in packets(list) { print(p.map { String(format: "%02x", $0) }.joined(separator: " ")) }
    }
    MIDIPortConnectSource(inPort, lcOut, nil)
    print("ready")
    DispatchQueue.global().async {
        while let line = readLine() {
            let bytes = line.split(separator: " ").compactMap { UInt8($0, radix: 16) }
            q.async { send(bytes, to: lcIn) }
        }
        q.async { quit() }
    }
} else {
    guard let mvIn = dests.first(where: { name($0).contains("Move") && name($0).contains("Standalone") }),
          let mvOut = sources.first(where: { name($0).contains("Move") && name($0).contains("Standalone") })
    else { fail("Move's USB-C Standalone Port not found") }
    var movePort = MIDIPortRef()
    MIDIInputPortCreateWithBlock(client, "lc" as CFString, &inPort) { list, _ in for p in packets(list) { send(p, to: mvIn) } }
    MIDIInputPortCreateWithBlock(client, "mv" as CFString, &movePort) { list, _ in for p in packets(list) { send(p, to: lcIn) } }
    MIDIPortConnectSource(inPort, lcOut, nil)
    MIDIPortConnectSource(movePort, mvOut, nil)
    print("relaying \(name(lcOut)) <-> \(name(mvOut)); ctrl-C to stop")
}
dispatchMain()
