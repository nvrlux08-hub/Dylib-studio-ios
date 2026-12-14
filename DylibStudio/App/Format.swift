import Foundation

/// Formatting helpers with no format-style type inference involved, so sizes
/// and durations render the same in every screen.
extension Int {
    /// "4.2 MB" style.
    var byteCountText: String {
        ByteCountFormatter.string(fromByteCount: Int64(self), countStyle: .file)
    }
}

extension TimeInterval {
    /// "3.2s" / "1m 4s" style.
    var durationText: String {
        if self < 1 {
            return String(format: "%.2fs", self)
        }
        if self < 60 {
            return String(format: "%.1fs", self)
        }
        let minutes = Int(self) / 60
        let seconds = Int(self) % 60
        return "\(minutes)m \(seconds)s"
    }
}
