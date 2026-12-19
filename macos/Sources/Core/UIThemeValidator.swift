import Foundation

extension UITheme {

    // MARK: - Validation Error

    enum ErrorCategory: String, Equatable, Hashable, Codable {
        case sizeLimitExceeded
        case nestingLimitExceeded
        case invalidEncoding
        case syntaxError
        case duplicateKey
        case unknownKey
        case nullValue
        case missingField
        case invalidType
        case unsupportedSchemaVersion
        case invalidIdentifier
        case reservedIdentifier
        case directoryMismatch
        case invalidVersion
        case incompatibleAppVersion
        case invalidLocale
        case disallowedMarkup
        case invalidBase
        case invalidTokenValue
        case outOfRange
        case bannedColor
        case unknownStyleGroup
        case unknownComponent
        case emptyOverride
        case disallowedSlot
        case unknownControlState
        case disallowedStateSlot
        case invalidTokenReference
        case invalidPreviewPath
    }

    struct ValidationError: Error, Equatable, CustomStringConvertible {
        let path: String
        let category: ErrorCategory
        let message: String

        var description: String {
            let prefix = path.isEmpty ? "<root>" : path
            return "[\(category.rawValue)] \(prefix): \(message)"
        }
    }

    // MARK: - Strict RFC-8259 UTF-8 Recursive-Descent JSON Parser

    enum StrictJSONValue: Equatable {
        case object([(String, StrictJSONValue)])
        case array([StrictJSONValue])
        case string(String)
        case number(raw: String, doubleValue: Double, isInteger: Bool, intValue: Int?)
        case bool(Bool)
        case null

        static func == (lhs: StrictJSONValue, rhs: StrictJSONValue) -> Bool {
            switch (lhs, rhs) {
            case (.null, .null): return true
            case (.bool(let a), .bool(let b)): return a == b
            case (.string(let a), .string(let b)): return a == b
            case (.number(let r1, let d1, let i1, let iv1), .number(let r2, let d2, let i2, let iv2)):
                return r1 == r2 && d1 == d2 && i1 == i2 && iv1 == iv2
            case (.array(let a), .array(let b)): return a == b
            case (.object(let a), .object(let b)):
                guard a.count == b.count else { return false }
                for idx in 0..<a.count {
                    if a[idx].0 != b[idx].0 || a[idx].1 != b[idx].1 { return false }
                }
                return true
            default:
                return false
            }
        }
    }

    struct StrictJSONParser {
        static let maxBytes = 256 * 1024 // 256 KiB
        static let maxDepth = 12

        private let bytes: [UInt8]
        private var index: Int = 0
        private var depth: Int = 0
        private var pathStack: [String] = []

        private init(bytes: [UInt8]) {
            self.bytes = bytes
        }

        static func parse(_ data: Data) -> Result<StrictJSONValue, ValidationError> {
            guard data.count <= maxBytes else {
                return .failure(ValidationError(
                    path: "",
                    category: .sizeLimitExceeded,
                    message: "JSON payload exceeds \(maxBytes) bytes (\(data.count) bytes)"
                ))
            }
            let bytes = [UInt8](data)
            guard String(bytes: bytes, encoding: .utf8) != nil else {
                return .failure(ValidationError(
                    path: "",
                    category: .invalidEncoding,
                    message: "Input is not valid UTF-8"
                ))
            }
            var parser = StrictJSONParser(bytes: bytes)
            do {
                parser.skipWhitespace()
                let value = try parser.parseValue()
                parser.skipWhitespace()
                if parser.index != parser.bytes.count {
                    throw parser.error(.syntaxError, "Unexpected trailing characters at byte offset \(parser.index)")
                }
                return .success(value)
            } catch let err as ValidationError {
                return .failure(err)
            } catch {
                return .failure(ValidationError(path: "", category: .syntaxError, message: "\(error)"))
            }
        }

        private var currentPath: String {
            pathStack.joined(separator: ".")
        }

        private func pathWith(_ segment: String) -> String {
            pathStack.isEmpty ? segment : currentPath + "." + segment
        }

        private func error(_ category: ErrorCategory, _ message: String, path: String? = nil) -> ValidationError {
            ValidationError(path: path ?? currentPath, category: category, message: message)
        }

        private mutating func skipWhitespace() {
            while index < bytes.count {
                switch bytes[index] {
                case 0x20, 0x09, 0x0A, 0x0D:
                    index += 1
                default:
                    return
                }
            }
        }

        private func peek() -> UInt8? {
            index < bytes.count ? bytes[index] : nil
        }

        private mutating func parseValue() throws -> StrictJSONValue {
            guard let ch = peek() else {
                throw error(.syntaxError, "Unexpected end of JSON input")
            }
            switch ch {
            case 0x7B: // '{'
                return try parseObject()
            case 0x5B: // '['
                return try parseArray()
            case 0x22: // '"'
                return .string(try parseString())
            case 0x74: // 't'
                try expectLiteral([0x74, 0x72, 0x75, 0x65], name: "true")
                return .bool(true)
            case 0x66: // 'f'
                try expectLiteral([0x66, 0x61, 0x6C, 0x73, 0x65], name: "false")
                return .bool(false)
            case 0x6E: // 'n'
                try expectLiteral([0x6E, 0x75, 0x6C, 0x6C], name: "null")
                return .null
            case 0x2D, 0x30...0x39: // '-' or '0'...'9'
                return try parseNumber()
            default:
                throw error(.syntaxError, "Unexpected byte 0x\(String(format: "%02X", ch)) at offset \(index)")
            }
        }

        private mutating func expectLiteral(_ literal: [UInt8], name: String) throws {
            guard index + literal.count <= bytes.count else {
                throw error(.syntaxError, "Unexpected EOF while parsing '\(name)'")
            }
            for i in 0..<literal.count {
                if bytes[index + i] != literal[i] {
                    throw error(.syntaxError, "Invalid literal while expecting '\(name)'")
                }
            }
            index += literal.count
        }

        private mutating func parseObject() throws -> StrictJSONValue {
            depth += 1
            if depth > Self.maxDepth {
                throw error(.nestingLimitExceeded, "JSON nesting depth exceeds maximum \(Self.maxDepth)")
            }
            defer { depth -= 1 }

            index += 1 // consume '{'
            skipWhitespace()

            var pairs: [(String, StrictJSONValue)] = []
            var seenKeys = Set<String>()

            if peek() == 0x7D { // '}'
                index += 1
                return .object(pairs)
            }

            while true {
                skipWhitespace()
                guard peek() == 0x22 else { // '"'
                    throw error(.syntaxError, "Expected string object key at offset \(index)")
                }
                let key = try parseString()
                if seenKeys.contains(key) {
                    throw error(.duplicateKey, "Duplicate JSON key '\(key)'", path: pathWith(key))
                }
                seenKeys.insert(key)

                skipWhitespace()
                guard peek() == 0x3A else { // ':'
                    throw error(.syntaxError, "Expected ':' after key '\(key)'", path: pathWith(key))
                }
                index += 1
                skipWhitespace()

                pathStack.append(key)
                let val = try parseValue()
                pathStack.removeLast()
                pairs.append((key, val))

                skipWhitespace()
                guard let next = peek() else {
                    throw error(.syntaxError, "Unterminated JSON object")
                }
                if next == 0x7D { // '}'
                    index += 1
                    return .object(pairs)
                }
                if next == 0x2C { // ','
                    index += 1
                    skipWhitespace()
                    if peek() == 0x7D {
                        throw error(.syntaxError, "Trailing comma is not allowed in JSON object")
                    }
                    continue
                }
                throw error(.syntaxError, "Expected ',' or '}' in JSON object at offset \(index)")
            }
        }

        private mutating func parseArray() throws -> StrictJSONValue {
            depth += 1
            if depth > Self.maxDepth {
                throw error(.nestingLimitExceeded, "JSON nesting depth exceeds maximum \(Self.maxDepth)")
            }
            defer { depth -= 1 }

            index += 1 // consume '['
            skipWhitespace()

            var elements: [StrictJSONValue] = []
            if peek() == 0x5D { // ']'
                index += 1
                return .array(elements)
            }

            var elemIdx = 0
            while true {
                skipWhitespace()
                pathStack.append("[\(elemIdx)]")
                let val = try parseValue()
                pathStack.removeLast()
                elements.append(val)
                elemIdx += 1

                skipWhitespace()
                guard let next = peek() else {
                    throw error(.syntaxError, "Unterminated JSON array")
                }
                if next == 0x5D { // ']'
                    index += 1
                    return .array(elements)
                }
                if next == 0x2C { // ','
                    index += 1
                    skipWhitespace()
                    if peek() == 0x5D {
                        throw error(.syntaxError, "Trailing comma is not allowed in JSON array")
                    }
                    continue
                }
                throw error(.syntaxError, "Expected ',' or ']' in JSON array at offset \(index)")
            }
        }

        private mutating func parseString() throws -> String {
            index += 1 // consume opening '"'
            var outputBytes: [UInt8] = []

            while index < bytes.count {
                let b = bytes[index]
                if b == 0x22 { // closing '"'
                    index += 1
                    guard let result = String(bytes: outputBytes, encoding: .utf8) else {
                        throw error(.invalidEncoding, "Invalid UTF-8 sequence in string")
                    }
                    return result
                }
                if b < 0x20 {
                    throw error(.syntaxError, "Unescaped control character 0x\(String(format: "%02X", b)) in string")
                }
                if b == 0x5C { // '\'
                    index += 1
                    guard index < bytes.count else {
                        throw error(.syntaxError, "Unterminated escape sequence in string")
                    }
                    let esc = bytes[index]
                    index += 1
                    switch esc {
                    case 0x22: outputBytes.append(0x22) // \"
                    case 0x5C: outputBytes.append(0x5C) // \\
                    case 0x2F: outputBytes.append(0x2F) // \/
                    case 0x62: outputBytes.append(0x08) // \b
                    case 0x66: outputBytes.append(0x0C) // \f
                    case 0x6E: outputBytes.append(0x0A) // \n
                    case 0x72: outputBytes.append(0x0D) // \r
                    case 0x74: outputBytes.append(0x09) // \t
                    case 0x75: // \uXXXX
                        let codeUnit = try parseHex4()
                        let scalarValue: UInt32
                        if (0xD800...0xDBFF).contains(codeUnit) {
                            guard index + 1 < bytes.count, bytes[index] == 0x5C, bytes[index + 1] == 0x75 else {
                                throw error(.syntaxError, "High surrogate must be followed by low surrogate escape")
                            }
                            index += 2
                            let lowUnit = try parseHex4()
                            guard (0xDC00...0xDFFF).contains(lowUnit) else {
                                throw error(.syntaxError, "Invalid low surrogate in \\u escape")
                            }
                            scalarValue = 0x10000 + ((UInt32(codeUnit) - 0xD800) << 10) + (UInt32(lowUnit) - 0xDC00)
                        } else if (0xDC00...0xDFFF).contains(codeUnit) {
                            throw error(.syntaxError, "Unexpected lone low surrogate in \\u escape")
                        } else {
                            scalarValue = UInt32(codeUnit)
                        }
                        guard let scalar = UnicodeScalar(scalarValue) else {
                            throw error(.syntaxError, "Invalid Unicode scalar from \\u escape")
                        }
                        outputBytes.append(contentsOf: String(scalar).utf8)
                    default:
                        throw error(.syntaxError, "Invalid escape character in string")
                    }
                } else {
                    outputBytes.append(b)
                    index += 1
                }
            }
            throw error(.syntaxError, "Unterminated JSON string")
        }

        private mutating func parseHex4() throws -> UInt16 {
            guard index + 4 <= bytes.count else {
                throw error(.syntaxError, "Incomplete \\uXXXX escape")
            }
            var value: UInt16 = 0
            for _ in 0..<4 {
                let c = bytes[index]
                index += 1
                let digit: UInt16
                switch c {
                case 48...57: digit = UInt16(c - 48)
                case 65...70: digit = UInt16(c - 55)
                case 97...102: digit = UInt16(c - 87)
                default:
                    throw error(.syntaxError, "Invalid hex digit in \\uXXXX escape")
                }
                value = (value << 4) | digit
            }
            return value
        }

        private mutating func parseNumber() throws -> StrictJSONValue {
            let start = index
            var hasFractionOrExp = false

            if peek() == 0x2D { // '-'
                index += 1
            }
            guard let firstDigit = peek() else {
                throw error(.syntaxError, "Incomplete number")
            }
            if firstDigit == 0x30 { // '0'
                index += 1
                if let next = peek(), (0x30...0x39).contains(next) {
                    throw error(.syntaxError, "Leading zeros are not allowed in JSON numbers")
                }
            } else if (0x31...0x39).contains(firstDigit) {
                index += 1
                while let d = peek(), (0x30...0x39).contains(d) {
                    index += 1
                }
            } else {
                throw error(.syntaxError, "Invalid number syntax")
            }

            if peek() == 0x2E { // '.'
                hasFractionOrExp = true
                index += 1
                guard let fracDigit = peek(), (0x30...0x39).contains(fracDigit) else {
                    throw error(.syntaxError, "Expected digit after decimal point")
                }
                index += 1
                while let d = peek(), (0x30...0x39).contains(d) {
                    index += 1
                }
            }

            if let expChar = peek(), expChar == 0x65 || expChar == 0x45 { // 'e' or 'E'
                hasFractionOrExp = true
                index += 1
                if let sign = peek(), sign == 0x2B || sign == 0x2D {
                    index += 1
                }
                guard let expDigit = peek(), (0x30...0x39).contains(expDigit) else {
                    throw error(.syntaxError, "Expected digit in number exponent")
                }
                index += 1
                while let d = peek(), (0x30...0x39).contains(d) {
                    index += 1
                }
            }

            let raw = String(decoding: bytes[start..<index], as: UTF8.self)
            guard let doubleVal = Double(raw), doubleVal.isFinite else {
                throw error(.invalidTokenValue, "Non-finite or out-of-range JSON number '\(raw)'")
            }
            let intVal = hasFractionOrExp ? nil : Int(raw)
            let isInt = !hasFractionOrExp && intVal != nil
            return .number(raw: raw, doubleValue: doubleVal, isInteger: isInt, intValue: intVal)
        }
    }

    // MARK: - v1 Theme Validator

    enum Validator {
        private static let allowedTopLevelKeys: Set<String> = [
            "schemaVersion", "id", "version", "minAppVersion",
            "name", "base", "tokens", "recipes", "components", "previews"
        ]
        private static let requiredTopLevelKeys: [String] = [
            "schemaVersion", "id", "version", "minAppVersion", "name", "base", "tokens"
        ]
        private static let allowedFontWeights: Set<Int> = [400, 500, 600, 700]
        static let previewLightRelativePath = "assets/preview-light.png"
        static let previewDarkRelativePath = "assets/preview-dark.png"

        static func isValidThemeID(_ id: String) -> Bool {
            let bytes = Array(id.utf8)
            guard bytes.count >= 1 && bytes.count <= 48 else { return false }
            guard (97...122).contains(bytes[0]) else { return false } // starts with 'a'...'z'
            guard bytes[bytes.count - 1] != 45 else { return false }  // cannot end with '-'
            var prevHyphen = false
            for b in bytes {
                if (97...122).contains(b) || (48...57).contains(b) {
                    prevHyphen = false
                } else if b == 45 { // '-'
                    if prevHyphen { return false }
                    prevHyphen = true
                } else {
                    return false
                }
            }
            return true
        }

        static func validate(
            data: Data,
            expectedDirectoryID: String? = nil,
            allowBuiltinID: Bool = false,
            appVersion: SemVer? = nil
        ) -> Result<ThemeDefinition, ValidationError> {
            let parsed: StrictJSONValue
            switch StrictJSONParser.parse(data) {
            case .success(let value):
                parsed = value
            case .failure(let err):
                return .failure(err)
            }

            do {
                let def = try validateRoot(
                    parsed,
                    expectedDirectoryID: expectedDirectoryID,
                    allowBuiltinID: allowBuiltinID,
                    appVersion: appVersion
                )
                return .success(def)
            } catch let err as ValidationError {
                return .failure(err)
            } catch {
                return .failure(ValidationError(path: "", category: .syntaxError, message: "\(error)"))
            }
        }

        private static func requireObject(_ value: StrictJSONValue, path: String) throws -> [(String, StrictJSONValue)] {
            switch value {
            case .object(let pairs): return pairs
            case .null: throw ValidationError(path: path, category: .nullValue, message: "Null value is not allowed")
            default: throw ValidationError(path: path, category: .invalidType, message: "Expected JSON object")
            }
        }

        private static func requireString(_ value: StrictJSONValue, path: String) throws -> String {
            switch value {
            case .string(let s): return s
            case .null: throw ValidationError(path: path, category: .nullValue, message: "Null value is not allowed")
            default: throw ValidationError(path: path, category: .invalidType, message: "Expected string")
            }
        }

        private static func requireBool(_ value: StrictJSONValue, path: String) throws -> Bool {
            switch value {
            case .bool(let b): return b
            case .null: throw ValidationError(path: path, category: .nullValue, message: "Null value is not allowed")
            default: throw ValidationError(path: path, category: .invalidType, message: "Expected boolean")
            }
        }

        private static func requireNumber(_ value: StrictJSONValue, path: String) throws -> Double {
            switch value {
            case .number(_, let d, _, _): return d
            case .null: throw ValidationError(path: path, category: .nullValue, message: "Null value is not allowed")
            default: throw ValidationError(path: path, category: .invalidType, message: "Expected number")
            }
        }

        private static func requireStrictInt(_ value: StrictJSONValue, path: String) throws -> Int {
            switch value {
            case .number(let raw, _, let isInteger, let intVal):
                guard isInteger, let iv = intVal, raw != "-0" else {
                    throw ValidationError(path: path, category: .invalidType, message: "Expected strict integer")
                }
                return iv
            case .null:
                throw ValidationError(path: path, category: .nullValue, message: "Null value is not allowed")
            default:
                throw ValidationError(path: path, category: .invalidType, message: "Expected strict integer")
            }
        }

        private static func toMap(_ pairs: [(String, StrictJSONValue)]) -> [String: StrictJSONValue] {
            var map: [String: StrictJSONValue] = [:]
            map.reserveCapacity(pairs.count)
            for (k, v) in pairs {
                map[k] = v
            }
            return map
        }

        private static func validateRoot(
            _ root: StrictJSONValue,
            expectedDirectoryID: String?,
            allowBuiltinID: Bool,
            appVersion: SemVer?
        ) throws -> ThemeDefinition {
            let pairs = try requireObject(root, path: "")
            for (k, v) in pairs {
                if !allowedTopLevelKeys.contains(k) {
                    throw ValidationError(path: k, category: .unknownKey, message: "Unknown top-level field '\(k)'")
                }
                if case .null = v {
                    throw ValidationError(path: k, category: .nullValue, message: "Null value is not allowed")
                }
            }
            let map = toMap(pairs)
            for req in requiredTopLevelKeys {
                if map[req] == nil {
                    throw ValidationError(path: req, category: .missingField, message: "Missing required field '\(req)'")
                }
            }

            // 1. schemaVersion
            let schemaVal = map["schemaVersion"]!
            let schemaVersion: Int
            switch schemaVal {
            case .number(let raw, _, let isInt, let iv):
                guard isInt, let v = iv, raw != "-0" else {
                    throw ValidationError(path: "schemaVersion", category: .unsupportedSchemaVersion, message: "schemaVersion must be integer 1")
                }
                guard v == 1 else {
                    throw ValidationError(path: "schemaVersion", category: .unsupportedSchemaVersion, message: "Unsupported schemaVersion \(v); only v1 is supported")
                }
                schemaVersion = v
            default:
                throw ValidationError(path: "schemaVersion", category: .unsupportedSchemaVersion, message: "schemaVersion must be integer 1")
            }

            // 2. id
            let id = try requireString(map["id"]!, path: "id")
            guard isValidThemeID(id) else {
                throw ValidationError(path: "id", category: .invalidIdentifier, message: "Invalid theme id '\(id)'")
            }
            if !allowBuiltinID && id == BuiltinThemes.liquidGlassID {
                throw ValidationError(path: "id", category: .reservedIdentifier, message: "Theme id 'liquid-glass' is reserved for the built-in baseline")
            }
            if let expectedDir = expectedDirectoryID, id != expectedDir {
                throw ValidationError(path: "id", category: .directoryMismatch, message: "Theme id '\(id)' does not match directory '\(expectedDir)'")
            }

            // 3. version & minAppVersion
            let versionStr = try requireString(map["version"]!, path: "version")
            guard let version = SemVer(strict: versionStr) else {
                throw ValidationError(path: "version", category: .invalidVersion, message: "Invalid strict semver '\(versionStr)'")
            }
            let minAppStr = try requireString(map["minAppVersion"]!, path: "minAppVersion")
            guard let minAppVersion = SemVer(strict: minAppStr) else {
                throw ValidationError(path: "minAppVersion", category: .invalidVersion, message: "Invalid strict semver '\(minAppStr)'")
            }
            if let currentApp = appVersion, minAppVersion > currentApp {
                throw ValidationError(
                    path: "minAppVersion",
                    category: .incompatibleAppVersion,
                    message: "Theme requires app version \(minAppVersion), current is \(currentApp)"
                )
            }

            // 4. name
            let name = try validateLocalizedName(map["name"]!)

            // 5. base
            let base = try requireString(map["base"]!, path: "base")
            guard base == BuiltinThemes.liquidGlassID else {
                throw ValidationError(path: "base", category: .invalidBase, message: "v1 theme base must be 'liquid-glass'")
            }

            // 6. tokens
            let (commonTokens, lightTokens, darkTokens) = try validateTokens(map["tokens"]!)

            // 7. recipes (optional)
            let recipes: [StyleGroup: StyleOverride]
            if let recipesVal = map["recipes"] {
                recipes = try validateRecipes(recipesVal)
            } else {
                recipes = [:]
            }

            // 8. components (optional)
            let components: [ComponentID: StyleOverride]
            if let componentsVal = map["components"] {
                components = try validateComponents(componentsVal)
            } else {
                components = [:]
            }

            // 9. previews (optional)
            let previews: PreviewPaths
            if let previewsVal = map["previews"] {
                previews = try validatePreviews(previewsVal)
            } else {
                previews = PreviewPaths()
            }

            return ThemeDefinition(
                schemaVersion: schemaVersion,
                id: id,
                version: version,
                minAppVersion: minAppVersion,
                name: name,
                base: base,
                commonTokens: commonTokens,
                lightTokens: lightTokens,
                darkTokens: darkTokens,
                recipes: recipes,
                components: components,
                previews: previews,
                isBuiltin: allowBuiltinID && id == BuiltinThemes.liquidGlassID
            )
        }

        private static func validateLocalizedName(_ val: StrictJSONValue) throws -> [String: String] {
            let pairs = try requireObject(val, path: "name")
            if pairs.isEmpty {
                throw ValidationError(path: "name", category: .invalidLocale, message: "name object must not be empty")
            }
            var result: [String: String] = [:]
            for (locale, locVal) in pairs {
                let locPath = "name.\(locale)"
                if locale.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                    throw ValidationError(path: "name", category: .invalidLocale, message: "Locale key must not be empty")
                }
                let text = try requireString(locVal, path: locPath)
                if text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                    throw ValidationError(path: locPath, category: .invalidLocale, message: "Localized name must not be empty")
                }
                if text.contains("<") || text.contains(">") {
                    throw ValidationError(path: locPath, category: .disallowedMarkup, message: "Localized name must not contain HTML/XML markup")
                }
                result[locale] = text
            }
            if result["zh-CN"] == nil {
                throw ValidationError(path: "name.zh-CN", category: .missingField, message: "Missing required 'zh-CN' localized name")
            }
            if result["en"] == nil {
                throw ValidationError(path: "name.en", category: .missingField, message: "Missing required 'en' localized name")
            }
            return result
        }

        private static func validateTokens(_ val: StrictJSONValue) throws -> (PartialCommonTokens, [ColorTokenKey: ColorValue], [ColorTokenKey: ColorValue]) {
            let pairs = try requireObject(val, path: "tokens")
            let allowedSubKeys: Set<String> = ["common", "light", "dark"]
            for (k, v) in pairs {
                if !allowedSubKeys.contains(k) {
                    throw ValidationError(path: "tokens.\(k)", category: .unknownKey, message: "Unknown tokens section '\(k)'")
                }
                if case .null = v {
                    throw ValidationError(path: "tokens.\(k)", category: .nullValue, message: "Null value is not allowed")
                }
            }
            let map = toMap(pairs)
            for req in ["common", "light", "dark"] {
                if map[req] == nil {
                    throw ValidationError(path: "tokens.\(req)", category: .missingField, message: "Missing required tokens.\(req) object")
                }
            }
            let common = try validateCommonTokens(map["common"]!)
            let light = try validateColorPalette(map["light"]!, pathPrefix: "tokens.light")
            let dark = try validateColorPalette(map["dark"]!, pathPrefix: "tokens.dark")
            return (common, light, dark)
        }

        private static func validateCommonTokens(_ val: StrictJSONValue) throws -> PartialCommonTokens {
            let pairs = try requireObject(val, path: "tokens.common")
            var result = PartialCommonTokens()
            for (k, v) in pairs {
                let keyPath = "tokens.common.\(k)"
                guard let key = CommonTokenKey(rawValue: k) else {
                    throw ValidationError(path: keyPath, category: .unknownKey, message: "Unknown common token '\(k)'")
                }
                switch key {
                case .typeTitle: result.typeTitle = try validateFontSpec(v, path: keyPath)
                case .typeSection: result.typeSection = try validateFontSpec(v, path: keyPath)
                case .typeBody: result.typeBody = try validateFontSpec(v, path: keyPath)
                case .typeCaption: result.typeCaption = try validateFontSpec(v, path: keyPath)
                case .typeNumber: result.typeNumber = try validateFontSpec(v, path: keyPath)
                case .spaceInline: result.spaceInline = try validateRangeDouble(v, min: 0, max: 48, path: keyPath)
                case .spaceRow: result.spaceRow = try validateRangeDouble(v, min: 0, max: 48, path: keyPath)
                case .spaceCard: result.spaceCard = try validateRangeDouble(v, min: 0, max: 48, path: keyPath)
                case .spacePage: result.spacePage = try validateRangeDouble(v, min: 0, max: 48, path: keyPath)
                case .spaceSection: result.spaceSection = try validateRangeDouble(v, min: 0, max: 48, path: keyPath)
                case .radiusCard: result.radiusCard = try validateRangeDouble(v, min: 0, max: 40, path: keyPath)
                case .radiusHero: result.radiusHero = try validateRangeDouble(v, min: 0, max: 40, path: keyPath)
                case .radiusWell: result.radiusWell = try validateRangeDouble(v, min: 0, max: 40, path: keyPath)
                case .strokeThin: result.strokeThin = try validateRangeDouble(v, min: 0.5, max: 2.0, path: keyPath)
                case .strokeFocus: result.strokeFocus = try validateRangeDouble(v, min: 1.0, max: 4.0, path: keyPath)
                case .materialContent:
                    let s = try requireString(v, path: keyPath)
                    guard s == MaterialKind.solid.rawValue else {
                        throw ValidationError(path: keyPath, category: .invalidTokenValue, message: "material.content must be 'solid'")
                    }
                    result.materialContent = .solid
                case .materialFloating:
                    let s = try requireString(v, path: keyPath)
                    guard s == MaterialKind.glass.rawValue || s == MaterialKind.solid.rawValue,
                          let kind = MaterialKind(rawValue: s) else {
                        throw ValidationError(path: keyPath, category: .invalidTokenValue, message: "material.floating must be 'glass' or 'solid'")
                    }
                    result.materialFloating = kind
                case .materialPrimary:
                    let s = try requireString(v, path: keyPath)
                    guard s == MaterialKind.inkGlass.rawValue || s == MaterialKind.solid.rawValue,
                          let kind = MaterialKind(rawValue: s) else {
                        throw ValidationError(path: keyPath, category: .invalidTokenValue, message: "material.primary must be 'inkGlass' or 'solid'")
                    }
                    result.materialPrimary = kind
                case .motionFeedback:
                    let ms = try requireStrictInt(v, path: keyPath)
                    guard (0...400).contains(ms) else {
                        throw ValidationError(path: keyPath, category: .outOfRange, message: "motion.feedback must be 0...400")
                    }
                    result.motionFeedback = ms
                case .motionTransition:
                    let ms = try requireStrictInt(v, path: keyPath)
                    guard (0...400).contains(ms) else {
                        throw ValidationError(path: keyPath, category: .outOfRange, message: "motion.transition must be 0...400")
                    }
                    result.motionTransition = ms
                case .iconFamily:
                    let s = try requireString(v, path: keyPath)
                    guard let fam = IconFamily(rawValue: s) else {
                        throw ValidationError(path: keyPath, category: .invalidTokenValue, message: "icon.family must be 'outline' or 'filled'")
                    }
                    result.iconFamily = fam
                }
            }
            return result
        }

        private static func validateFontSpec(_ val: StrictJSONValue, path: String) throws -> FontSpec {
            let pairs = try requireObject(val, path: path)
            let allowed: Set<String> = ["family", "size", "weight", "tabular"]
            for (k, v) in pairs {
                if !allowed.contains(k) {
                    throw ValidationError(path: "\(path).\(k)", category: .unknownKey, message: "Unknown font spec key '\(k)'")
                }
                if case .null = v {
                    throw ValidationError(path: "\(path).\(k)", category: .nullValue, message: "Null value is not allowed")
                }
            }
            let map = toMap(pairs)
            for req in ["family", "size", "weight", "tabular"] {
                if map[req] == nil {
                    throw ValidationError(path: "\(path).\(req)", category: .missingField, message: "Missing font spec field '\(req)'")
                }
            }
            let famStr = try requireString(map["family"]!, path: "\(path).family")
            guard let family = FontFamily(rawValue: famStr) else {
                throw ValidationError(path: "\(path).family", category: .invalidTokenValue, message: "Invalid font family '\(famStr)'")
            }
            let size = try validateRangeDouble(map["size"]!, min: 12, max: 64, path: "\(path).size")
            let weight = try requireStrictInt(map["weight"]!, path: "\(path).weight")
            guard allowedFontWeights.contains(weight) else {
                throw ValidationError(path: "\(path).weight", category: .invalidTokenValue, message: "Font weight must be 400, 500, 600, or 700")
            }
            let tabular = try requireBool(map["tabular"]!, path: "\(path).tabular")
            return FontSpec(family: family, size: size, weight: weight, tabular: tabular)
        }

        private static func validateRangeDouble(_ val: StrictJSONValue, min: Double, max: Double, path: String) throws -> Double {
            let num = try requireNumber(val, path: path)
            guard num >= min && num <= max else {
                throw ValidationError(path: path, category: .outOfRange, message: "Value \(num) outside allowed range \(min)...\(max)")
            }
            return num
        }

        private static func validateColorPalette(_ val: StrictJSONValue, pathPrefix: String) throws -> [ColorTokenKey: ColorValue] {
            let pairs = try requireObject(val, path: pathPrefix)
            var result: [ColorTokenKey: ColorValue] = [:]
            for (k, v) in pairs {
                let keyPath = "\(pathPrefix).\(k)"
                guard let key = ColorTokenKey(rawValue: k) else {
                    throw ValidationError(path: keyPath, category: .unknownKey, message: "Unknown color token '\(k)'")
                }
                let hexStr = try requireString(v, path: keyPath)
                guard let color = ColorValue(hex: hexStr) else {
                    throw ValidationError(path: keyPath, category: .invalidTokenValue, message: "Invalid hex color '\(hexStr)'")
                }
                if color.isBannedDesignBlue {
                    throw ValidationError(path: keyPath, category: .bannedColor, message: "Color '\(hexStr)' is prohibited by DESIGN.md")
                }
                result[key] = color
            }
            return result
        }

        private static func validateRecipes(_ val: StrictJSONValue) throws -> [StyleGroup: StyleOverride] {
            let pairs = try requireObject(val, path: "recipes")
            var result: [StyleGroup: StyleOverride] = [:]
            for (groupKey, overrideVal) in pairs {
                let groupPath = "recipes.\(groupKey)"
                guard let group = StyleGroup(rawValue: groupKey) else {
                    throw ValidationError(path: groupPath, category: .unknownStyleGroup, message: "Unknown style group '\(groupKey)'")
                }
                result[group] = try validateStyleOverride(
                    overrideVal,
                    pathPrefix: groupPath,
                    openSlots: Registry.openSlots(for: group)
                )
            }
            return result
        }

        private static func validateComponents(_ val: StrictJSONValue) throws -> [ComponentID: StyleOverride] {
            let pairs = try requireObject(val, path: "components")
            var result: [ComponentID: StyleOverride] = [:]
            for (compKey, overrideVal) in pairs {
                let compPath = "components.\(compKey)"
                guard let compID = ComponentID(rawValue: compKey) else {
                    throw ValidationError(path: compPath, category: .unknownComponent, message: "Unknown component ID '\(compKey)'")
                }
                result[compID] = try validateStyleOverride(
                    overrideVal,
                    pathPrefix: compPath,
                    openSlots: Registry.openSlots(for: compID)
                )
            }
            return result
        }

        private static func validateStyleOverride(
            _ val: StrictJSONValue,
            pathPrefix: String,
            openSlots: Set<Slot>
        ) throws -> StyleOverride {
            let pairs = try requireObject(val, path: pathPrefix)
            let allowed: Set<String> = ["slots", "states"]
            for (k, v) in pairs {
                if !allowed.contains(k) {
                    throw ValidationError(path: "\(pathPrefix).\(k)", category: .unknownKey, message: "Unknown style override key '\(k)'")
                }
                if case .null = v {
                    throw ValidationError(path: "\(pathPrefix).\(k)", category: .nullValue, message: "Null value is not allowed")
                }
            }
            let map = toMap(pairs)
            var override = StyleOverride()

            if let slotsVal = map["slots"] {
                let slotPairs = try requireObject(slotsVal, path: "\(pathPrefix).slots")
                for (slotKey, refVal) in slotPairs {
                    let slotPath = "\(pathPrefix).slots.\(slotKey)"
                    guard let slot = Slot(rawValue: slotKey), openSlots.contains(slot) else {
                        throw ValidationError(path: slotPath, category: .disallowedSlot, message: "Slot '\(slotKey)' is not open for '\(pathPrefix)'")
                    }
                    let tokenRef = try requireString(refVal, path: slotPath)
                    guard Registry.isAllowedTokenRef(tokenRef, for: slot, in: nil) else {
                        throw ValidationError(path: slotPath, category: .invalidTokenReference, message: "Token reference '\(tokenRef)' is not allowed for slot '\(slotKey)'")
                    }
                    override.slots[slot] = tokenRef
                }
            }

            if let statesVal = map["states"] {
                let statePairs = try requireObject(statesVal, path: "\(pathPrefix).states")
                for (stateKey, stateSlotVal) in statePairs {
                    let statePath = "\(pathPrefix).states.\(stateKey)"
                    guard let state = ControlState(rawValue: stateKey) else {
                        throw ValidationError(path: statePath, category: .unknownControlState, message: "Unknown control state '\(stateKey)'")
                    }
                    let stateSlotPairs = try requireObject(stateSlotVal, path: statePath)
                    if stateSlotPairs.isEmpty {
                        throw ValidationError(path: statePath, category: .emptyOverride, message: "State override '\(stateKey)' must not be empty")
                    }
                    var slotMap: [Slot: String] = [:]
                    for (slotKey, refVal) in stateSlotPairs {
                        let slotPath = "\(statePath).\(slotKey)"
                        guard let slot = Slot(rawValue: slotKey) else {
                            throw ValidationError(path: slotPath, category: .disallowedSlot, message: "Unknown slot '\(slotKey)'")
                        }
                        guard openSlots.contains(slot) else {
                            throw ValidationError(path: slotPath, category: .disallowedSlot, message: "Slot '\(slotKey)' is not open for '\(pathPrefix)'")
                        }
                        guard Registry.stateMutableSlots.contains(slot) else {
                            throw ValidationError(path: slotPath, category: .disallowedStateSlot, message: "State '\(stateKey)' cannot modify non-color slot '\(slotKey)'")
                        }
                        let tokenRef = try requireString(refVal, path: slotPath)
                        guard Registry.isAllowedTokenRef(tokenRef, for: slot, in: state) else {
                            throw ValidationError(path: slotPath, category: .invalidTokenReference, message: "Token reference '\(tokenRef)' is not allowed for slot '\(slotKey)' in state '\(stateKey)'")
                        }
                        slotMap[slot] = tokenRef
                    }
                    override.states[state] = slotMap
                }
            }

            if override.slots.isEmpty && override.states.isEmpty {
                throw ValidationError(path: pathPrefix, category: .emptyOverride, message: "Style override must declare at least one non-empty 'slots' or 'states' entry")
            }
            return override
        }

        private static func validatePreviews(_ val: StrictJSONValue) throws -> PreviewPaths {
            let pairs = try requireObject(val, path: "previews")
            let allowed: Set<String> = ["light", "dark"]
            var result = PreviewPaths()
            for (k, v) in pairs {
                let previewPath = "previews.\(k)"
                if !allowed.contains(k) {
                    throw ValidationError(path: previewPath, category: .unknownKey, message: "Unknown previews key '\(k)'")
                }
                let pathStr = try requireString(v, path: previewPath)
                if k == "light" {
                    guard pathStr == previewLightRelativePath else {
                        throw ValidationError(path: previewPath, category: .invalidPreviewPath, message: "previews.light must be exactly '\(previewLightRelativePath)'")
                    }
                    result.light = pathStr
                } else {
                    guard pathStr == previewDarkRelativePath else {
                        throw ValidationError(path: previewPath, category: .invalidPreviewPath, message: "previews.dark must be exactly '\(previewDarkRelativePath)'")
                    }
                    result.dark = pathStr
                }
            }
            return result
        }
    }
}
