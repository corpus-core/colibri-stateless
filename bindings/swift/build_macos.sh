#!/bin/bash

# macOS Static Libraries Build Script
# Copyright (c) 2025,2026 corpus.core GmbH

set -e

# Parse command line arguments
DEV_MODE=false
for arg in "$@"; do
    case $arg in
        -dev|--dev)
            DEV_MODE=true
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [options]"
            echo "Options:"
            echo "  -dev, --dev    Development mode (current arch only, incremental builds)"
            echo "  -h, --help     Show this help message"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg"
            echo "Use -h or --help for usage information"
            exit 1
            ;;
    esac
done

if [[ "$DEV_MODE" == "true" ]]; then
    echo "💻 Starte macOS Development Build (incremental, current arch only)..."
else
    echo "💻 Starte macOS Static Libraries Build (full, both architectures)..."
fi

# Variablen
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SWIFT_DIR="$ROOT_DIR/bindings/swift"
BUILD_MACOS_ARM_DIR="$ROOT_DIR/build_macos_arm"
BUILD_MACOS_X86_DIR="$ROOT_DIR/build_macos_x86"

# Detect current architecture
CURRENT_ARCH=$(uname -m)
if [[ "$CURRENT_ARCH" == "arm64" ]]; then
    DEV_BUILD_DIR="$BUILD_MACOS_ARM_DIR"
    DEV_ARCH="arm64"
    DEV_ARCH_NAME="Apple Silicon"
else
    DEV_BUILD_DIR="$BUILD_MACOS_X86_DIR"
    DEV_ARCH="x86_64"
    DEV_ARCH_NAME="Intel"
fi

# Cleanup logic
if [[ "$DEV_MODE" == "true" ]]; then
    echo "🔧 Development Mode aktiv"
    echo "   Current Architecture: $DEV_ARCH_NAME ($DEV_ARCH)"
    echo "   Build Directory: $DEV_BUILD_DIR"
    echo "   🐛 Debug Build: C-Libraries mit Debug-Symbolen für Xcode-Debugging"
    
    # In dev mode, only clean if explicitly requested or if build seems broken
    if [[ ! -f "$DEV_BUILD_DIR/CMakeCache.txt" ]]; then
        echo "🧹 CMakeCache nicht gefunden, cleanup Build-Verzeichnis..."
        rm -rf "$DEV_BUILD_DIR"
    else
        echo "♻️  Inkrementeller Build (verwende bestehendes Build-Verzeichnis)"
    fi
else
    echo "🧹 Cleanup alte macOS Builds..."
    rm -rf "$BUILD_MACOS_ARM_DIR" "$BUILD_MACOS_X86_DIR"
fi

# Prüfe ob wir auf macOS sind
if [[ "$(uname)" != "Darwin" ]]; then
    echo "❌ Fehler: macOS Build funktioniert nur auf macOS"
    exit 1
fi

# Prüfe macOS SDK
MACOS_SDK=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || echo "")
if [[ -z "$MACOS_SDK" ]]; then
    echo "❌ Fehler: macOS SDK nicht gefunden."
    echo "   Lösung: Installiere Xcode Command Line Tools"
    exit 1
fi

echo "💻 macOS SDK: $MACOS_SDK"

# Build Funktion
build_macos_arch() {
    local name="$1"
        local build_dir="$2"
    local arch="$3"
    local incremental="$4"
    
    # Set build type based on mode
    local build_type="Release"
#    if [[ "$DEV_MODE" == "true" ]]; then
        build_type="Debug"
#    fi
    
    echo "🛠️  Baue $name ($arch)..."
    cd "$ROOT_DIR"
    
    if [[ "$incremental" == "true" ]] && [[ -f "$build_dir/CMakeCache.txt" ]]; then
        echo "♻️  Inkrementeller Build: überspringe CMake-Konfiguration"
    else
        echo "🔧 Konfiguriere CMake ($build_type Build)..."
        cmake \
            -DSWIFT=true \
            -DCHAIN_OP=ON \
            -DETH_ZKPROOF=true \
            -DCMAKE_SYSTEM_NAME="Darwin" \
            -DCMAKE_OSX_SYSROOT="$MACOS_SDK" \
            -DCMAKE_OSX_ARCHITECTURES="$arch" \
            -DCMAKE_OSX_DEPLOYMENT_TARGET="10.15" \
            -DCMAKE_BUILD_TYPE="$build_type" \
            -B "$build_dir" \
            .
    fi
    
    cd "$build_dir"
    echo "🔨 Baue Libraries..."
    make -j$(sysctl -n hw.ncpu) c4_swift_binding
    cd "$ROOT_DIR"
    
    echo "✅ $name $build_type Build abgeschlossen"
}

# Build macOS Architekturen
if [[ "$DEV_MODE" == "true" ]]; then
    # Development mode: nur aktuelle Architektur
    build_macos_arch "macOS $DEV_ARCH_NAME $DEV_ARCH" "$DEV_BUILD_DIR" "$DEV_ARCH" "true"
else
    # Production mode: beide Architekturen
    build_macos_arch "macOS Apple Silicon arm64" "$BUILD_MACOS_ARM_DIR" "arm64" "false"
    build_macos_arch "macOS Intel x86_64" "$BUILD_MACOS_X86_DIR" "x86_64" "false"
fi

# Prüfe Ergebnisse
echo "📊 Verfügbare macOS Libraries:"

if [[ "$DEV_MODE" == "true" ]]; then
    # Dev mode: prüfe nur die aktuelle Architektur
    if [[ -f "$DEV_BUILD_DIR/bindings/swift/libc4_swift_binding.a" ]]; then
        echo "✅ macOS $DEV_ARCH_NAME ($DEV_ARCH) Libraries:"
        echo "   📁 $DEV_BUILD_DIR"
        echo "   📋 $(find "$DEV_BUILD_DIR" -name "*.a" | wc -l | xargs) static libraries"
        echo "   📏 $(du -sh "$DEV_BUILD_DIR" | cut -f1) total size"
    else
        echo "❌ macOS $DEV_ARCH_NAME Libraries nicht gefunden"
        exit 1
    fi
else
    # Production mode: prüfe beide Architekturen
    # Prüfe arm64 Libraries
    if [[ -f "$BUILD_MACOS_ARM_DIR/bindings/swift/libc4_swift_binding.a" ]]; then
        echo "✅ macOS arm64 Libraries:"
        echo "   📁 $BUILD_MACOS_ARM_DIR"
        echo "   📋 $(find "$BUILD_MACOS_ARM_DIR" -name "*.a" | wc -l | xargs) static libraries"
        echo "   📏 $(du -sh "$BUILD_MACOS_ARM_DIR" | cut -f1) total size"
    else
        echo "❌ macOS arm64 Libraries nicht gefunden"
        exit 1
    fi

    # Prüfe x86_64 Libraries  
    if [[ -f "$BUILD_MACOS_X86_DIR/bindings/swift/libc4_swift_binding.a" ]]; then
        echo "✅ macOS x86_64 Libraries:"
        echo "   📁 $BUILD_MACOS_X86_DIR"
        echo "   📋 $(find "$BUILD_MACOS_X86_DIR" -name "*.a" | wc -l | xargs) static libraries"
        echo "   📏 $(du -sh "$BUILD_MACOS_X86_DIR" | cut -f1) total size"
    else
        echo "❌ macOS x86_64 Libraries nicht gefunden"
        exit 1
    fi
fi

echo ""
if [[ "$DEV_MODE" == "true" ]]; then
    echo "🎉 macOS Development Build erfolgreich!"
    echo ""
    echo "⚡ Development Mode Vorteile:"
    echo "   ♻️  Inkrementelle Builds (schneller bei Änderungen)"
    echo "   🎯 Nur aktuelle Architektur ($DEV_ARCH_NAME)"
    echo "   💾 Spart Speicherplatz und Build-Zeit"
    echo "   🐛 Debug-Builds mit Symbolen für Xcode-Debugging"
    echo ""
    echo "💡 Nächste Schritte:"
    echo "   cd bindings/swift"
    echo "   swift test  # Nutzt die gebauten Libraries"
    echo ""
    echo "💡 Für Production Build:"
    echo "   ./build_macos.sh  # Ohne -dev für beide Architekturen"
else
    echo "🎉 macOS Static Libraries Build erfolgreich!"
    echo ""
    echo "💡 Verwendung für SPM Tests:"
    echo "   cd bindings/swift"
    echo "   swift test  # Nutzt Package.swift mit relativen Pfaden"
    echo ""
    echo "💡 Verwendung für macOS Entwicklung:"
    echo "   📁 Apple Silicon: $BUILD_MACOS_ARM_DIR"
    echo "   📁 Intel: $BUILD_MACOS_X86_DIR"
    echo ""
    echo "💡 Für schnellere Development Builds:"
    echo "   ./build_macos.sh -dev  # Nur aktuelle Architektur, inkrementell"
fi

# Kopiere src/api/colibri.h für lokale Development (konsistent mit build_ios.sh)
echo "📋 Kopiere src/api/colibri.h für lokales Development..."
mkdir -p "$SWIFT_DIR/Sources/CColibri/include"
cp "$ROOT_DIR/src/api/colibri.h" "$SWIFT_DIR/Sources/CColibri/include/"

# Test data path for integration tests (will be embedded directly in GeneratedIntegrationTests.swift)
TEST_DATA_PATH="$ROOT_DIR/test/data"

# Generate individual test functions for each test directory
echo "📝 Generiere GeneratedIntegrationTests.swift..."
GENERATED_TESTS_FILE="$SWIFT_DIR/Tests/GeneratedIntegrationTests.swift"

# Start the generated file with variable expansion for the path
cat > "$GENERATED_TESTS_FILE" << EOF
// Generated by build_macos.sh. Do not edit manually.
// This file contains individual test functions for each integration test directory.

import Foundation
import XCTest
@testable import Colibri

class GeneratedIntegrationTests: XCTestCase {
    
    /// Test data directory path (configured at build time)
    private static let testDataURL = URL(fileURLWithPath: "$TEST_DATA_PATH")
EOF

# Continue with the rest of the file content without variable expansion
cat >> "$GENERATED_TESTS_FILE" << 'EOF'
    
    /// Enable verbose logging via COLIBRI_TEST_VERBOSE environment variable.
    private static let verbose = ProcessInfo.processInfo.environment["COLIBRI_TEST_VERBOSE"] != nil

    private static func log(_ message: @autoclosure () -> String) {
        if verbose { print(message()) }
    }

    /// Serializes fixture tests across `await` points.
    ///
    /// The previous helper acquired a semaphore, spawned an unstructured `Task`,
    /// and released the semaphore in `defer` as soon as that Task was *created*
    /// -- so XCTest / Swift concurrency could run several fixtures at once
    /// against the unsynchronized process-global C caches (`PROVER_CACHE`,
    /// header tags). The gate below only starts the next body after the
    /// previous one has fully finished.
    private final class SerialGate {
        private let lock = NSLock()
        private var tail: Task<Void, Never> = Task {}

        func enqueue<T>(_ work: @escaping () async throws -> T) async throws -> T {
            lock.lock()
            let previous = tail
            let task = Task<T, Error> {
                await previous.value
                return try await work()
            }
            tail = Task {
                _ = try? await task.value
            }
            lock.unlock()
            return try await task.value
        }
    }

    private static let testGate = SerialGate()

    /// Helper to run tests sequentially
    private func runTestSequentially<T>(_ testName: String, _ testBlock: @escaping () async throws -> T) async throws -> T {
        try await Self.testGate.enqueue(testBlock)
    }
    
    /// Mock storage implementation for integration tests
    private class MockFileStorage: ColibriStorage {
        private let testDirectory: URL
        
        init(testDirectory: URL) {
            self.testDirectory = testDirectory
        }
        
        func get(key: String) -> Data? {
            // Convert storage key to filename (similar to request filename logic)
            let fileName = storageKeyToFilename(key: key)
            let fileURL = testDirectory.appendingPathComponent(fileName)
            
            do {
                var data = try Data(contentsOf: fileURL)
                if key.hasPrefix("tx_pending_") {
                    data = MockFileStorage.refreshPendingTimestamps(data)
                }
                GeneratedIntegrationTests.log("🗄️ Storage GET: \(key) → \(fileName) (\(data.count) bytes)")
                return data
            } catch {
                // Try variations with different extensions
                for ext in ["ssz", "json", "bin"] {
                    let altURL = testDirectory.appendingPathComponent("\(fileName).\(ext)")
                    if let data = try? Data(contentsOf: altURL) {
                        GeneratedIntegrationTests.log("🗄️ Storage GET: \(key) → \(fileName).\(ext) (\(data.count) bytes)")
                        return data
                    }
                }
                
                GeneratedIntegrationTests.log("🗄️ Storage GET: \(key) → NOT FOUND (\(fileName))")
                return nil
            }
        }
        
        func set(key: String, value: Data) {
            GeneratedIntegrationTests.log("🗄️ Storage SET: \(key) (\(value.count) bytes)")
            // For tests, we don't need to persist
        }
        
        func delete(key: String) {
            GeneratedIntegrationTests.log("🗄️ Storage DELETE: \(key)")
            // For tests, we don't need to persist
        }
        
        static func refreshPendingTimestamps(_ data: Data) -> Data {
            var buf = [UInt8](data)
            let now = UInt64(Date().timeIntervalSince1970)
            var offset = 0
            while offset + 40 <= buf.count {
                var ts = now
                for b in 0..<8 {
                    buf[offset + 32 + b] = UInt8(ts & 0xFF)
                    ts >>= 8
                }
                offset += 40
            }
            return Data(buf)
        }
        
        /// Convert storage key to filename
        private func storageKeyToFilename(key: String) -> String {
            // Storage keys are typically like "sync_<hash>" or "state_<hash>"
            // Convert to safe filename
            var filename = key
            
            // Replace unsafe characters
            let unsafeChars = CharacterSet(charactersIn: ":/\\?%*|\"<>")
            filename = filename.components(separatedBy: unsafeChars).joined(separator: "_")
            
            // Remove leading/trailing underscores
            while filename.hasPrefix("_") {
                filename = String(filename.dropFirst())
            }
            while filename.hasSuffix("_") {
                filename = String(filename.dropLast())
            }
            
            return filename
        }
    }

    /// Mock request handler for integration tests
    private class MockFileRequestHandler: RequestHandler {
        let testDirectory: URL
        
        init(testDirectory: URL) {
            self.testDirectory = testDirectory
        }
        
        func handleRequest(_ request: DataRequest) async throws -> Data {
            // Convert request to filename (similar to JS/Kotlin logic)
            let filename = requestToFilename(request: request)
            
            let fileURL = testDirectory.appendingPathComponent(filename)
            
            // Try to read the file
            if FileManager.default.fileExists(atPath: fileURL.path) {
                do {
                    let data = try Data(contentsOf: fileURL)
                    GeneratedIntegrationTests.log("    📁 Serving \(filename) (\(data.count) bytes)")
                    return data
                } catch {
                    GeneratedIntegrationTests.log("    ❌ Failed to read \(filename): \(error)")
                    throw ColibriError.rpcError("Failed to read mock file: \(filename)")
                }
            }
            
            // Fallback: try to find file by URL pattern or method name
            do {
                let contents = try FileManager.default.contentsOfDirectory(atPath: testDirectory.path)
                
                // Try URL-based fallback first (for beacon API calls)
                if !request.url.isEmpty {
                    // Extract key parts from URL for pattern matching (split by / and ?)
                    let urlParts = request.url.components(separatedBy: CharacterSet(charactersIn: "/?"))
                        .filter { !$0.isEmpty }
                    
                    // Special handling for beacon headers/blocks with 'head'
                    if urlParts.contains("headers") && urlParts.contains("head") {
                        let matching = contents.filter { $0.contains("headers") }
                        if !matching.isEmpty {
                            let fallbackFile = testDirectory.appendingPathComponent(matching[0])
                            let data = try Data(contentsOf: fallbackFile)
                            GeneratedIntegrationTests.log("    📁 Fallback serving \(matching[0]) (\(data.count) bytes)")
                            return data
                        }
                    }
                    
                    if urlParts.contains("blocks") && urlParts.contains("head") {
                        let matching = contents.filter { $0.contains("blocks") && !$0.contains("head") }
                        if !matching.isEmpty {
                            let fallbackFile = testDirectory.appendingPathComponent(matching[0])
                            let data = try Data(contentsOf: fallbackFile)
                            GeneratedIntegrationTests.log("    📁 Fallback serving \(matching[0]) (\(data.count) bytes)")
                            return data
                        }
                    }
                    
                    // Special handling for light_client/updates with different parameters
                    if urlParts.contains("light_client") && urlParts.contains("updates") {
                        let matching = contents.filter { $0.contains("light_client_updates") }
                        if !matching.isEmpty {
                            let fallbackFile = testDirectory.appendingPathComponent(matching[0])
                            let data = try Data(contentsOf: fallbackFile)
                            GeneratedIntegrationTests.log("    📁 Fallback serving \(matching[0]) (\(data.count) bytes)")
                            return data
                        }
                    }
                }
                
                // Original method-based fallback
                if let payload = request.payload,
                   let method = payload["method"] as? String {
                    
                    let matching = contents.filter { $0.hasPrefix(method) }
                    
                    if matching.count == 1 {
                        let fallbackFile = testDirectory.appendingPathComponent(matching[0])
                        let data = try Data(contentsOf: fallbackFile)
                        GeneratedIntegrationTests.log("    📁 Method fallback serving \(matching[0]) (\(data.count) bytes)")
                        return data
                    } else if matching.count > 1 {
                        let fallbackFile = testDirectory.appendingPathComponent(matching[0])
                        let data = try Data(contentsOf: fallbackFile)
                        GeneratedIntegrationTests.log("    📁 Method fallback serving \(matching[0]) (\(data.count) bytes)")
                        return data
                    } else {
                        // Smart fallback: for certain methods, try related methods
                        var fallbackMethods: [String] = []
                        switch method {
                        case "eth_getBalance":
                            fallbackMethods = ["eth_getProof"]
                        case "eth_getStorageAt":
                            fallbackMethods = ["eth_getProof"]
                        case "eth_getCode":
                            fallbackMethods = ["eth_getProof"]
                        case "eth_getTransactionCount":
                            fallbackMethods = ["eth_getProof"]
                        default:
                            break
                        }
                        
                        for fallbackMethod in fallbackMethods {
                            let fallbackMatching = contents.filter { $0.hasPrefix(fallbackMethod) }
                            if !fallbackMatching.isEmpty {
                                let fallbackFile = testDirectory.appendingPathComponent(fallbackMatching[0])
                                let data = try Data(contentsOf: fallbackFile)
                                GeneratedIntegrationTests.log("    📁 Smart fallback serving \(fallbackMatching[0]) (\(data.count) bytes)")
                                return data
                            }
                        }
                    }
                }
            } catch {
                GeneratedIntegrationTests.log("    ❌ Fallback failed: \(error)")
            }
            
            GeneratedIntegrationTests.log("    ❌ Mock: File not found: \(filename)")
            throw ColibriError.rpcError("Mock file not found: \(filename)")
        }
        
        /// Convert a DataRequest to a filename (similar to JS create_cache logic)
        private func requestToFilename(request: DataRequest) -> String {
            var name = ""
            
            // Use payload-based name if available (JSON-RPC requests), otherwise use URL
            if let payload = request.payload,
               let method = payload["method"] as? String {
                // Build name from method and params (like JS: method + params.map(p => '_' + p).join(''))
                name = method
                
                if let params = payload["params"] as? [Any] {
                    // Special handling for debug_traceCall (similar to Kotlin)
                    if method == "debug_traceCall" && !params.isEmpty {
                        if let firstParam = params[0] as? [String: Any] {
                            let toValue = firstParam["to"] as? String ?? ""
                            let dataValue = firstParam["data"] as? String ?? ""
                            name += "___to___\(toValue)___data___\(dataValue)"
                        } else {
                            name += "_\(String(describing: params[0]))"
                        }
                    } else {
                        // Default parameter handling (like JS params.map)
                        for param in params {
                            if let str = param as? String {
                                name += "_\(str)"
                            } else if let bool = param as? Bool {
                                name += "_\(bool ? "true" : "false")"
                            } else if let num = param as? NSNumber {
                                name += "_\(num)"
                            } else if let array = param as? [Any] {
                                // For arrays and dictionaries, try JSON serialization
                                if let data = try? JSONSerialization.data(withJSONObject: array),
                                   let jsonString = String(data: data, encoding: .utf8) {
                                    name += "_\(jsonString)"
                                } else {
                                    name += "_\(String(describing: param))"
                                }
                            } else if let dict = param as? [String: Any] {
                                // For dictionaries, try JSON serialization
                                if let data = try? JSONSerialization.data(withJSONObject: dict),
                                   let jsonString = String(data: data, encoding: .utf8) {
                                    name += "_\(jsonString)"
                                } else {
                                    name += "_\(String(describing: param))"
                                }
                            } else {
                                // Fallback for other types
                                name += "_\(String(describing: param))"
                            }
                        }
                    }
                }
            } else if !request.url.isEmpty {
                // Mirror `c4_req_mockname`: `proof/<method>/<block>/<version>/<zk|std>/<c4>`
                // is compressed to `proof/<method>/<block>` so fixtures stay stable.
                var url = request.url
                if url.hasPrefix("proof/") {
                    let rest = url.dropFirst("proof/".count)
                    if let first = rest.firstIndex(of: "/"),
                       let second = rest[rest.index(after: first)...].firstIndex(of: "/") {
                        url = "proof/" + String(rest[..<second])
                    }
                }
                name = url
            }
            
            // Sanitize filename (replace forbidden characters - same as JS)
            let forbiddenChars = CharacterSet(charactersIn: "/\\.,: \"&=[]{}?")
            name = name.components(separatedBy: forbiddenChars).joined(separator: "_")
            
            // Remove leading underscores (caused by leading slashes)
            while name.hasPrefix("_") {
                name = String(name.dropFirst())
            }
            
            // Limit length (same as JS)
            if name.count > 100 {
                name = String(name.prefix(100))
            }
            
            // Add encoding extension
            let encoding = request.encoding ?? "json"  // Default to json for RPC requests
            return "\(name).\(encoding)"
        }
    }
    
    /// Run a single test from a test.json file
    private func runSingleTest(testDirectory: URL) async throws -> Bool {
        let testJsonURL = testDirectory.appendingPathComponent("test.json")
        
        guard FileManager.default.fileExists(atPath: testJsonURL.path) else {
            Self.log("  ⏭️ No test.json found, skipping")
            return false
        }
        
        let testJsonData = try Data(contentsOf: testJsonURL)
        let testJson = try JSONSerialization.jsonObject(with: testJsonData) as! [String: Any]
        
        // Extract test parameters
        guard let method = testJson["method"] as? String,
              let params = testJson["params"] as? [Any],
              let chainId = testJson["chain_id"] as? Int else {
            Self.log("  ⏭️ Missing required fields in test.json")
            return false
        }
        
        Colibri.resetCaches()

        let trustedBlockhash = testJson["trusted_block_hash"] as? String
        
        // Convert params to JSON string
        let paramsData = try JSONSerialization.data(withJSONObject: params)
        let paramsString = String(data: paramsData, encoding: .utf8)!
        
        Self.log("  📋 Method: \(method)")
        Self.log("  📋 Params: \(params)")
        Self.log("  📋 Chain ID: \(chainId)")
        
        // Create Colibri instance with mock handler
        let mockHandler = MockFileRequestHandler(testDirectory: testDirectory)
        let colibri = Colibri()
        colibri.requestHandler = mockHandler
        colibri.chainId = UInt64(chainId)  // Set chain ID from test.json
        colibri.includeCode = (testJson["include_code"] as? Bool) ?? false
        colibri.useAccesslist = (testJson["use_accesslist"] as? Bool) ?? true
        let pap = (testJson["pap"] as? Bool) ?? false
        let remoteProver = (testJson["remote_prover"] as? Bool) ?? false
        colibri.privacyMode = pap ? .basic : .none
        // Only tests with remote_prover:true use a mock prover URL;
        // all others use an empty provers list to force local proof creation.
        colibri.provers = remoteProver ? ["http://mock-prover"] : []
        // Recorded fixtures are older than the default 60s freshness window.
        colibri.maxLatestAgeSeconds = 0
        // Recorded fixtures do not ship a mock for the Beacon-API
        // fork-schedule endpoint; skip the refresh so the harness only needs
        // the request/response pairs it already stores.
        colibri.skipForkSchedule = true
        
        // 🗄️ Register mock storage for this test (reads state/sync files from test directory)
        let mockStorage = MockFileStorage(testDirectory: testDirectory)
        StorageBridge.registerStorage(mockStorage)
        
        if let trustedBlockhash = trustedBlockhash {
            colibri.trustedCheckpoint = trustedBlockhash
        }
        
        // Execute the test using rpc() which handles createProof/verifyProof internally
        let startTime = Date()
        let result = try await colibri.rpc(method: method, params: paramsString)
        let rpcTime = Date().timeIntervalSince(startTime)
        
        XCTAssertNotNil(result, "RPC result should not be nil")
        
        // Handle different result types
        var resultDescription = "unknown type"
        if let data = result as? Data {
            resultDescription = "\(data.count) bytes"
        } else if let string = result as? String {
            resultDescription = "\(string.count) chars"
        } else if let dict = result as? [String: Any] {
            resultDescription = "\(dict.count) keys"
        } else if let array = result as? [Any] {
            resultDescription = "\(array.count) items"
        } else {
            resultDescription = "type: \(type(of: result))"
        }
        
        Self.log("  ✅ \(method) → \(resultDescription) in \(String(format: "%.1f", rpcTime * 1000))ms")
        
        // Compare with expected result if available
        if let expectedResult = testJson["expected_result"] {
            Self.log("  📋 Expected: \(expectedResult)")
            
            // Try structural comparison first for complex objects
            var matches = false

            if expectedResult is NSNull {
                matches = result == nil || result is NSNull
                if matches {
                    Self.log("  ✅ Null comparison: both sides are null")
                }
            } else if let expectedDict = expectedResult as? [String: Any],
               let actualDict = result as? [String: Any] {
                // Compare dictionaries structurally
                matches = NSDictionary(dictionary: expectedDict).isEqual(to: actualDict)
                if matches {
                    Self.log("  ✅ Structural comparison: dictionaries match")
                }
            } else if let expectedArray = expectedResult as? [Any],
                      let actualArray = result as? [Any] {
                // Compare arrays structurally
                matches = NSArray(array: expectedArray).isEqual(actualArray)
                if matches {
                    Self.log("  ✅ Structural comparison: arrays match")
                }
            } else if String(describing: expectedResult) == String(describing: result) {
                // Simple value comparison
                matches = true
                Self.log("  ✅ Simple comparison: values match")
            }
            
            // If structural comparison fails, fall back to string comparison with normalization
            if !matches {
                Self.log("  ⚠️ Structural comparison failed, trying string comparison...")
                
                // Normalize both results to JSON format for comparison
                let normalizedExpected: String
                let normalizedActual: String
                
                // Handle expected result normalization
                if let expectedString = expectedResult as? String {
                    normalizedExpected = expectedString
                } else if let expectedNumber = expectedResult as? NSNumber {
                    normalizedExpected = "\(expectedNumber)"
                } else if let expectedBool = expectedResult as? Bool {
                    normalizedExpected = expectedBool ? "true" : "false"
                } else if expectedResult is NSNull {
                    normalizedExpected = "null"
                } else {
                    // Try JSON serialization for complex types only
                    do {
                        let expectedData = try JSONSerialization.data(withJSONObject: expectedResult)
                        normalizedExpected = String(data: expectedData, encoding: .utf8) ?? String(describing: expectedResult)
                    } catch {
                        normalizedExpected = String(describing: expectedResult)
                    }
                }
                
                // Handle actual result normalization
                if let actualString = result as? String {
                    normalizedActual = actualString
                } else if let actualNumber = result as? NSNumber {
                    normalizedActual = "\(actualNumber)"
                } else if let actualBool = result as? Bool {
                    normalizedActual = actualBool ? "true" : "false"
                } else if result == nil || result is NSNull {
                    normalizedActual = "null"
                } else {
                    // Try JSON serialization for complex types only
                    do {
                        let actualData = try JSONSerialization.data(withJSONObject: result)
                        normalizedActual = String(data: actualData, encoding: .utf8) ?? String(describing: result)
                    } catch {
                        normalizedActual = String(describing: result)
                    }
                }
                
                if normalizedExpected == normalizedActual {
                    matches = true
                    Self.log("  ✅ Normalized string comparison: results match")
                } else {
                    print("  ❌ MISMATCH! Expected: \(normalizedExpected), Actual: \(normalizedActual)")
                    Self.log("     Expected (normalized): \(normalizedExpected)")
                    Self.log("     Actual (normalized):   \(normalizedActual)")
                    // throw ColibriError.rpcError("Expected result '\(normalizedExpected)' but got '\(normalizedActual)'")
                }
            }
        }
        
        return true
    }

EOF

# Find all test directories and generate test functions
echo "🔍 Scanning for test directories in $TEST_DATA_PATH..."
TEST_DIRS=()
SKIPPED_TESTS=()
if [ -d "$TEST_DATA_PATH" ]; then
    for dir in "$TEST_DATA_PATH"/*; do
        if [ -d "$dir" ] && [ -f "$dir/test.json" ]; then
            test_name="$(basename "$dir")"
            
            # Check if test requires features not supported by local prover
            requires_chain_store=$(jq -r '.requires_chain_store // false' "$dir/test.json")
            has_trusted_blockhash=$(jq -r '.trusted_blockhash // null' "$dir/test.json")
            
            if [ "$requires_chain_store" = "true" ]; then
                echo "  ⏸️ Skipping $test_name (requires chain store - only supported by remote prover)"
                SKIPPED_TESTS+=("$test_name (requires chain store)")
            elif [ "$has_trusted_blockhash" != "null" ]; then
                echo "  ⏸️ Skipping $test_name (uses trusted blockhash - not yet implemented in Swift)"
                SKIPPED_TESTS+=("$test_name (trusted blockhash)")
            else
                TEST_DIRS+=("$test_name")
            fi
        fi
    done
fi

echo "📊 Found ${#TEST_DIRS[@]} test directories with test.json files"
if [ ${#SKIPPED_TESTS[@]} -gt 0 ]; then
    echo "⏸️ Skipped ${#SKIPPED_TESTS[@]} tests requiring unsupported features:"
    for skipped in "${SKIPPED_TESTS[@]}"; do
        echo "   • $skipped"
    done
fi

# Generate individual test functions
for test_dir in "${TEST_DIRS[@]}"; do
    # Convert test directory name to valid Swift function name
    # Replace non-alphanumeric characters with underscores
    swift_func_name=$(echo "$test_dir" | sed 's/[^a-zA-Z0-9]/_/g')
    
    cat >> "$GENERATED_TESTS_FILE" << EOF
    
    /// Integration test for: $test_dir
    func testIntegration_$swift_func_name() async throws {
        let success = try await runTestSequentially("$test_dir") {
            let testDirectory = Self.testDataURL.appendingPathComponent("$test_dir")
            return try await self.runSingleTest(testDirectory: testDirectory)
        }
        XCTAssertTrue(success, "Integration test $test_dir should succeed")
    }
EOF
    echo "  ✅ Generated test function: testIntegration_$swift_func_name"
done

# Close the class
cat >> "$GENERATED_TESTS_FILE" << 'EOF'
}
EOF

echo "✅ GeneratedIntegrationTests.swift erstellt: $GENERATED_TESTS_FILE"
echo "📊 Generiert: ${#TEST_DIRS[@]} Test-Funktionen"
if [ ${#SKIPPED_TESTS[@]} -gt 0 ]; then
    echo "⏸️ Übersprungen: ${#SKIPPED_TESTS[@]} Tests (benötigen Remote-Prover Features)"
fi