// Canonical JSON (schemas/README.md §3): the byte form used to compare spot documents across C++ and Swift
// and, after normalization, to hash the spot key. Same rules as tools/schemas/canonicalize.py:
// null-valued object members dropped, keys sorted by code point, no whitespace, minimal string escaping,
// integral numbers below 2^53 as integers, other numbers in shortest round-trip form.
import Foundation

public enum CanonicalJSON {
    public enum Failure: Error { case invalidJSON(String) }

    public static func canonicalize(_ data: Data) throws -> String {
        let obj: Any
        do {
            obj = try JSONSerialization.jsonObject(with: data, options: [.fragmentsAllowed])
        } catch {
            throw Failure.invalidJSON("\(error)")
        }
        var out = ""
        write(obj, into: &out)
        return out
    }
    public static func canonicalize(_ text: String) throws -> String { try canonicalize(Data(text.utf8)) }
    public static func canonicalize<T: Encodable>(encoding value: T) throws -> String {
        try canonicalize(JSONEncoder().encode(value))
    }

    private static func write(_ v: Any, into out: inout String) {
        switch v {
        case is NSNull:
            out += "null"
        case let n as NSNumber:
            if CFGetTypeID(n) == CFBooleanGetTypeID() { out += n.boolValue ? "true" : "false" }
            else { out += number(n.doubleValue) }
        case let s as String:
            string(s, into: &out)
        case let a as [Any]:
            out += "["
            for (i, x) in a.enumerated() {
                if i > 0 { out += "," }
                write(x, into: &out)
            }
            out += "]"
        case let o as [String: Any]:
            let keys = o.keys.filter { !(o[$0] is NSNull) }.sorted {
                $0.unicodeScalars.lexicographicallyPrecedes($1.unicodeScalars) { $0.value < $1.value }
            }
            out += "{"
            for (i, k) in keys.enumerated() {
                if i > 0 { out += "," }
                string(k, into: &out)
                out += ":"
                write(o[k]!, into: &out)
            }
            out += "}"
        default:
            out += "null"
        }
    }

    static func number(_ d: Double) -> String {
        if d == d.rounded(), abs(d) < 9_007_199_254_740_992 { return String(Int64(d)) }
        return "\(d)"
    }

    private static func string(_ s: String, into out: inout String) {
        out += "\""
        for u in s.unicodeScalars {
            switch u {
            case "\"": out += "\\\""
            case "\\": out += "\\\\"
            case "\n": out += "\\n"
            case "\r": out += "\\r"
            case "\t": out += "\\t"
            case "\u{08}": out += "\\b"
            case "\u{0C}": out += "\\f"
            default:
                if u.value < 0x20 { out += String(format: "\\u%04x", u.value) }
                else { out.unicodeScalars.append(u) }
            }
        }
        out += "\""
    }
}
