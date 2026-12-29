// Host unit tests: pairing-file validation + helper message framing.
// Run: swiftc -o /tmp/jit_unit_test DBTBench/Sources/DBTBench/JITMessages.swift tests/jit_unit_test.swift && /tmp/jit_unit_test
import Foundation

var passed = 0, failed = 0
func check(_ name: String, _ cond: Bool) {
    if cond { passed += 1 } else { failed += 1; print("FAIL \(name)") }
}
func plist(_ dict: [String: Any], binary: Bool = false) -> Data {
    try! PropertyListSerialization.data(
        fromPropertyList: dict,
        format: binary ? .binary : .xml, options: 0)
}
let good: [String: Any] = [
    "public_key": Data(repeating: 1, count: 32),
    "private_key": Data(repeating: 2, count: 32),
    "identifier": "test-host-id",
]
check("valid xml pairing", PairingFileValidator.isValid(plist(good)))
check("valid binary pairing", PairingFileValidator.isValid(plist(good, binary: true)))
check("empty rejected", !PairingFileValidator.isValid(Data()))
check("garbage rejected", !PairingFileValidator.isValid(Data("hello".utf8)))
var short = good; short["public_key"] = Data(repeating: 1, count: 31)
check("short public_key rejected", !PairingFileValidator.isValid(plist(short)))
var nopriv = good; nopriv.removeValue(forKey: "private_key")
check("missing private_key rejected", !PairingFileValidator.isValid(plist(nopriv)))
var noid = good; noid["identifier"] = ""
check("empty identifier rejected", !PairingFileValidator.isValid(plist(noid)))
let arrayPlist = try! PropertyListSerialization.data(
    fromPropertyList: [1, 2, 3], format: .xml, options: 0)
check("array plist rejected", !PairingFileValidator.isValid(arrayPlist))

// Message framing: JSON round-trip for each operation.
for req in [DBTJITRequest.prepare(pairingData: plist(good), rsdPort: 49152),
            DBTJITRequest.enable(targetPID: 4242, pairingData: plist(good),
                                 scriptBase64: "aGVsbG8=", rsdPort: nil),
            DBTJITRequest.resetDDI] {
    let data = try! JSONEncoder().encode(req)
    let back = try! JSONDecoder().decode(DBTJITRequest.self, from: data)
    check("roundtrip \(req.operation.rawValue)",
          back.operation == req.operation
          && back.targetPID == req.targetPID
          && back.pairingData == req.pairingData
          && back.scriptBase64 == req.scriptBase64
          && back.rsdPort == req.rsdPort)
}
let resp = DBTJITRequest.Response(success: true, message: "ok", txmPresent: true)
let rdata = try! JSONEncoder().encode(resp)
let rback = try! JSONDecoder().decode(DBTJITRequest.Response.self, from: rdata)
check("response roundtrip", rback.success && rback.message == "ok" && rback.txmPresent == true)
check("item keys distinct", DBTJITRequest.itemKey != DBTJITRequest.Response.itemKey)

print("jit_unit_test: \(passed) passed, \(failed) failed")
exit(failed == 0 ? 0 : 1)
