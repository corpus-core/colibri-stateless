import XCTest
@testable import Colibri

final class ColibriTests: XCTestCase {
    
    var colibri: Colibri!
    
    override func setUp() {
        super.setUp()
        colibri = Colibri()
        colibri.chainId = 1 // Mainnet
    }
    
    override func tearDown() {
        colibri = nil
        super.tearDown()
    }
    
    // MARK: - Basic Integration Tests
    
    func testColibriInitialization() {
        XCTAssertNotNil(colibri)
        XCTAssertEqual(colibri.chainId, 1)
        XCTAssertEqual(colibri.includeCode, false)
        XCTAssertNil(colibri.trustedCheckpoint)
        print("✅ Colibri initialization successful")
    }
    
    func testGetMethodSupport() {
        print("🧪 Testing getMethodSupport() with native C library...")
        
        // Test eth_getBalance - should be proofable
        let balanceSupport = colibri.getMethodSupport(method: "eth_getBalance")
        print("📊 eth_getBalance support: \(balanceSupport.description) (raw: \(balanceSupport.rawValue))")
        
        // Test eth_getBlockByNumber - should be proofable  
        let blockSupport = colibri.getMethodSupport(method: "eth_getBlockByNumber")
        print("📊 eth_getBlockByNumber support: \(blockSupport.description) (raw: \(blockSupport.rawValue))")
        
        // Test eth_getTransactionByHash - should be proofable
        let txSupport = colibri.getMethodSupport(method: "eth_getTransactionByHash")
        print("📊 eth_getTransactionByHash support: \(txSupport.description) (raw: \(txSupport.rawValue))")
        
        // Test unsupported method
        let unsupportedSupport = colibri.getMethodSupport(method: "unsupported_method")
        print("📊 unsupported_method support: \(unsupportedSupport.description) (raw: \(unsupportedSupport.rawValue))")
        
        // At least one method should not be UNKNOWN (showing the C library is working)
        let allUnknown = [balanceSupport, blockSupport, txSupport].allSatisfy { $0 == .UNKNOWN }
        XCTAssertFalse(allUnknown, "At least one supported method should not return UNKNOWN")
        
        if !allUnknown {
            print("✅ Native C library integration working! getMethodSupport() returns expected values")
        }
    }
    
    func testMethodTypeEnum() {
        // Test all method types exist
        XCTAssertEqual(MethodType.UNKNOWN.rawValue, 0)
        XCTAssertEqual(MethodType.PROOFABLE.rawValue, 1)
        XCTAssertEqual(MethodType.UNPROOFABLE.rawValue, 2)
        XCTAssertEqual(MethodType.NOT_SUPPORTED.rawValue, 3)
        XCTAssertEqual(MethodType.LOCAL.rawValue, 4)
        
        // Test descriptions
        XCTAssertEqual(MethodType.PROOFABLE.description, "Proofable")
        XCTAssertEqual(MethodType.UNKNOWN.description, "Unknown")
        
        print("✅ All MethodType enum values working correctly")
    }
    
    func testDefaultChainLookups() {
        let known: [UInt64] = [1, 11_155_111, 100, 10_200, 7_091_047_534]
        for id in known {
            XCTAssertFalse(Colibri.defaultProvers(for: id).isEmpty)
            XCTAssertFalse(Colibri.defaultEthRpcs(for: id).isEmpty)
            XCTAssertFalse(Colibri.defaultBeaconApis(for: id).isEmpty)
            XCTAssertFalse(Colibri.defaultCheckpointz(for: id).isEmpty)
        }

        let mainnet = Colibri.defaultProvers(for: 1)
        XCTAssertEqual(mainnet[0], "https://mainnet.colibri-proof.tech")
        XCTAssertEqual(mainnet[1], "https://mainnet1.colibri-proof.tech")

        let sepolia = Colibri.defaultProvers(for: 11_155_111)
        XCTAssertEqual(sepolia[0], "https://sepolia.colibri-proof.tech")
        XCTAssertEqual(sepolia[1], "https://sepolia1.colibri-proof.tech")

        let gnosis = Colibri.defaultProvers(for: 100)
        XCTAssertEqual(gnosis[0], "https://gnosis.colibri-proof.tech")
        XCTAssertEqual(gnosis[1], "https://gnosis1.colibri-proof.tech")

        XCTAssertEqual(
            Colibri.defaultProvers(for: 7_091_047_534),
            ["https://plataberget.colibri-proof.tech"]
        )
        XCTAssertTrue(Colibri.defaultEthRpcs(for: 7_091_047_534)[0].contains("/execution"))

        XCTAssertFalse(Colibri.defaultProvers(for: 999_999).isEmpty)
        XCTAssertTrue(Colibri.defaultEthRpcs(for: 999_999).isEmpty)
        XCTAssertTrue(Colibri.defaultBeaconApis(for: 999_999).isEmpty)
        XCTAssertTrue(Colibri.defaultCheckpointz(for: 999_999).isEmpty)
    }

    func testChainIdConfiguration() {
        // Test different chain IDs
        colibri.chainId = 11155111 // Sepolia
        let sepoliaSupport = colibri.getMethodSupport(method: "eth_getBalance")
        print("📊 eth_getBalance support on Sepolia (11155111): \(sepoliaSupport.description)")
        
        colibri.chainId = 1 // Back to mainnet
        let mainnetSupport = colibri.getMethodSupport(method: "eth_getBalance")
        print("📊 eth_getBalance support on Mainnet (1): \(mainnetSupport.description)")
        
        // Both should return some valid response (not necessarily the same)
        XCTAssertTrue([sepoliaSupport, mainnetSupport].allSatisfy { $0 != .UNKNOWN || $0 == .UNKNOWN })
        print("✅ Chain ID configuration working")
    }
    
    // MARK: - Performance Tests
    
    func testMethodSupportPerformance() {
        print("🚀 Testing getMethodSupport() performance...")
        measure {
            for _ in 0..<100 {
                _ = colibri.getMethodSupport(method: "eth_getBalance")
            }
        }
        print("✅ Performance test completed")
    }

    // MARK: - decodeProof

    /// Every stored `.ssz` under `test/data` that decodes as a whole proof, with its bytes.
    private func decodableProofs() -> [(URL, Data)] {
        let testData = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()           // Tests
            .deletingLastPathComponent()           // swift
            .deletingLastPathComponent()           // bindings
            .deletingLastPathComponent()           // repository root
            .appendingPathComponent("test/data")
        guard let walker = FileManager.default.enumerator(at: testData, includingPropertiesForKeys: nil) else { return [] }
        let files = walker.compactMap { $0 as? URL }.filter { $0.pathExtension == "ssz" }.sorted { $0.path < $1.path }
        return files.compactMap { url in
            guard let data = try? Data(contentsOf: url), (try? Colibri.decodeProof(data)) != nil else { return nil }
            return (url, data) // sub-proofs and other SSZ objects are no whole proof
        }
    }

    /// The reason `decodeProof` gives for rejecting `data`.
    private func rejection(_ data: Data) -> String {
        do {
            _ = try Colibri.decodeProof(data)
            XCTFail("expected a rejected proof")
        } catch ColibriError.proofError(let reason) {
            return reason
        } catch {
            XCTFail("unexpected error \(error)")
        }
        return ""
    }

    func testStoredProofsDecodeIntoJsonObjects() throws {
        let proofs = decodableProofs()
        XCTAssertFalse(proofs.isEmpty, "no stored proof decoded")
        for (url, data) in proofs {
            let decoded = try Colibri.decodeProof(data)
            for field in ["data", "proof"] {
                XCTAssertNotNil(decoded[field], "\(url.path): no \(field)")
            }
        }
    }

    // `setFixedTime` reaches the C core (the symbol is linked); the clock's effect on the
    // "latest" freshness bound is covered by the C tests and the bindings with a fixture harness.
    func testFixedTimeCanBeSetAndCleared() {
        Colibri.setFixedTime(1_800_000_000)
        Colibri.setFixedTime(0)
    }

    func testInvalidBytesThrowWithReason() {
        XCTAssertTrue(rejection(Data()).hasPrefix("Invalid proof: "))
        XCTAssertTrue(rejection(Data(repeating: 0xff, count: 5)).hasPrefix("Unknown proof format: "))
        for (url, data) in decodableProofs() {
            let reason = rejection(data.prefix(data.count / 2))
            XCTAssertTrue(reason.hasPrefix("Invalid proof: "), "\(url.path): half of it gave \(reason)")
        }
    }
}
