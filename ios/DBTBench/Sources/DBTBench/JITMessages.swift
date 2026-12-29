// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from SiliconShift/Husk built-in JIT (GPL-2.0-or-later);
// see Resources/legal/ in the app bundle.
import Foundation

/// Codable messages shared by DBT Bench and its JIT helper extension. Compiled into
/// both targets. Each travels as JSON in an extension request's item
/// (userInfo[itemKey]), to the helper and back.
struct DBTJITRequest: Codable, Sendable {
    static let itemKey = "dbt-jit-request"

    enum Operation: String, Codable, Sendable {
        /// Check LocalDevVPN and download, mount and verify the Developer Disk Image.
        case prepare
        /// Attach to `targetPID` and run the JIT script until it detaches.
        case enable
        case resetDDI
    }

    let operation: Operation
    let targetPID: Int32?
    let pairingData: Data?
    let scriptBase64: String?
    /// The port the device is currently advertising for RemotePairing. iOS picks
    /// a new one when it boots; nil means StikJIT's default.
    let rsdPort: UInt16?

    static func prepare(pairingData: Data, rsdPort: UInt16? = nil) -> DBTJITRequest {
        DBTJITRequest(operation: .prepare, targetPID: nil,
                       pairingData: pairingData, scriptBase64: nil, rsdPort: rsdPort)
    }

    static func enable(targetPID: Int32, pairingData: Data,
                       scriptBase64: String, rsdPort: UInt16? = nil) -> DBTJITRequest {
        DBTJITRequest(operation: .enable, targetPID: targetPID,
                       pairingData: pairingData, scriptBase64: scriptBase64, rsdPort: rsdPort)
    }

    static var resetDDI: DBTJITRequest {
        DBTJITRequest(operation: .resetDDI, targetPID: nil,
                       pairingData: nil, scriptBase64: nil, rsdPort: nil)
    }

    struct Response: Codable, Sendable {
        static let itemKey = "dbt-jit-response"
        let success: Bool
        let message: String
        let txmPresent: Bool?
    }
}

/// RPPairing plist validation, shared by the app and host tests.
enum PairingFileValidator {
    static func isValid(_ data: Data) -> Bool {
        guard !data.isEmpty,
              let plist = try? PropertyListSerialization.propertyList(
                  from: data, options: [], format: nil),
              let dictionary = plist as? [String: Any],
              let publicKey = dictionary["public_key"] as? Data,
              publicKey.count == 32,
              let privateKey = dictionary["private_key"] as? Data,
              privateKey.count == 32,
              let identifier = dictionary["identifier"] as? String,
              !identifier.isEmpty
        else { return false }
        return true
    }
}
