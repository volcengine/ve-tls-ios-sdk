//
//  ProducerConfigurationDefaultsTests.swift
//  ContractTests
//
//  Producer configuration default tests.
//

import XCTest
@testable import VolcengineTLSProducer

final class ProducerConfigurationDefaultsTests: XCTestCase {

    func testPublicDefaults() throws {
        let config = try ProducerConfiguration()

        // Batch
        XCTAssertEqual(config.batch.maxLogCount, 1024)
        XCTAssertEqual(config.batch.maxRawBytes, 1024 * 1024)
        XCTAssertEqual(config.batch.linger, 3, accuracy: 0.0001)

        // Buffer
        XCTAssertEqual(config.buffer.maxBytes, 64 * 1024 * 1024)
        XCTAssertEqual(config.buffer.fullPolicy, .reject)

        // Sender
        XCTAssertEqual(config.sendConcurrency, 1)
        XCTAssertEqual(config.compression, .lz4)
        XCTAssertEqual(config.persistence, .disabled)

        // Timeouts
        XCTAssertEqual(config.connectTimeout, 10, accuracy: 0.0001)
        XCTAssertEqual(config.requestTimeout, 90, accuracy: 0.0001)

        // Metadata
#if os(macOS)
        XCTAssertEqual(config.metadata.source, "macOS")
#else
        XCTAssertEqual(config.metadata.source, "iOS")
#endif
        XCTAssertNil(config.metadata.fileName)
        XCTAssertTrue(config.metadata.tags.isEmpty)

        // Expiry
        XCTAssertEqual(config.maxLogAge, 0, accuracy: 0.0001)
        XCTAssertEqual(config.expiredLogPolicy, .rewriteTimestamp)
        XCTAssertFalse(config.rewriteLogTimeToSendTime)
        XCTAssertEqual(config.unauthorizedPolicy, .retain)

        // producerID
        XCTAssertNil(config.producerID)
    }

    func testDefaultCallbackQueueIsSDKOwnedSerialUtilityQueue() throws {
        let config = try ProducerConfiguration()
        XCTAssertNotIdentical(config.callbackQueue, DispatchQueue.main)
        let label = config.callbackQueue.label
        XCTAssertEqual(label, "com.volcengine.tls.producer.callback")
        XCTAssertEqual(
            config.callbackQueue.qos.qosClass.rawValue,
            DispatchQoS.QoSClass.utility.rawValue)
    }

    func testDefaultURLSessionConfigurationIsEphemeral() throws {
        let config = try ProducerConfiguration()
        XCTAssertNil(config.urlSessionConfiguration.urlCache)
        XCTAssertNil(config.urlSessionConfiguration.httpCookieStorage)
        XCTAssertNil(config.urlSessionConfiguration.urlCredentialStorage)
        XCTAssertFalse(config.urlSessionConfiguration.httpShouldSetCookies)
    }

    func testDefaultAutomaticLifecycleHandling() throws {
#if os(macOS)
        XCTAssertFalse(ProducerConfiguration.defaultAutomaticLifecycleHandling())
        let config = try ProducerConfiguration()
        XCTAssertFalse(config.automaticLifecycleHandling)
#else
        // XCTest runs in an app process (no NSExtension key) → true.
        XCTAssertTrue(ProducerConfiguration.defaultAutomaticLifecycleHandling())
        let config = try ProducerConfiguration()
        XCTAssertTrue(config.automaticLifecycleHandling)
#endif
    }

    func testExplicitAutomaticLifecycleHandlingOverride() throws {
        let config = try ProducerConfiguration(automaticLifecycleHandling: false)
        XCTAssertFalse(config.automaticLifecycleHandling)
    }

    // MARK: - Validation

    func testInvalidBatchMaxLogCount() {
        XCTAssertThrowsError(
            try ProducerConfiguration(batch: BatchConfiguration(maxLogCount: 0))
        ) { error in
            assertConfigurationError(error, containing: "maxLogCount")
        }
    }

    func testInvalidBatchMaxRawBytes() {
        XCTAssertThrowsError(
            try ProducerConfiguration(batch: BatchConfiguration(maxRawBytes: 0))
        ) { error in
            assertConfigurationError(error, containing: "maxRawBytes")
        }
    }

    func testBatchContractUpperBoundsAreAcceptedAtTheBoundary() throws {
        XCTAssertNoThrow(try ProducerConfiguration(
            batch: BatchConfiguration(
                maxLogCount: 10_000,
                maxRawBytes: 19 * 512 * 1024)))
    }

    func testBatchContractUpperBoundsAreRejected() {
        XCTAssertThrowsError(try ProducerConfiguration(
            batch: BatchConfiguration(maxLogCount: 10_001))) { error in
            assertConfigurationError(error, containing: "maxLogCount")
        }
        XCTAssertThrowsError(try ProducerConfiguration(
            batch: BatchConfiguration(maxRawBytes: 19 * 512 * 1024 + 1))) { error in
            assertConfigurationError(error, containing: "maxRawBytes")
        }
    }

    func testBatchContractUpperBoundsAreRevalidatedAfterMutationAtOpen() async throws {
        var countConfiguration = try ProducerConfiguration()
        countConfiguration.batch.maxLogCount = 10_001
        let countAdapter = RecordingAdapter()
        do {
            _ = try await Producer.open(
                adapter: countAdapter,
                configuration: countConfiguration,
                credentials: .testing)
            XCTFail("expected mutated maxLogCount to fail at open")
        } catch let error as ProducerError {
            assertConfigurationError(error, containing: "maxLogCount")
        }
        XCTAssertEqual(countAdapter.openCallCount, 0)

        var bytesConfiguration = try ProducerConfiguration()
        bytesConfiguration.batch.maxRawBytes = 19 * 512 * 1024 + 1
        let bytesAdapter = RecordingAdapter()
        do {
            _ = try await Producer.open(
                adapter: bytesAdapter,
                configuration: bytesConfiguration,
                credentials: .testing)
            XCTFail("expected mutated maxRawBytes to fail at open")
        } catch let error as ProducerError {
            assertConfigurationError(error, containing: "maxRawBytes")
        }
        XCTAssertEqual(bytesAdapter.openCallCount, 0)
    }

    func testNegativeLingerRejected() {
        XCTAssertThrowsError(
            try ProducerConfiguration(batch: BatchConfiguration(linger: -1))
        ) { error in
            assertConfigurationError(error, containing: "linger")
        }
    }

    func testInvalidBufferMaxBytes() {
        XCTAssertThrowsError(
            try ProducerConfiguration(buffer: BufferConfiguration(maxBytes: 0))
        ) { error in
            assertConfigurationError(error, containing: "maxBytes")
        }
    }

    func testMobileBufferCapacityUpperBound() throws {
        XCTAssertNoThrow(try ProducerConfiguration(
            buffer: BufferConfiguration(maxBytes: 256 * 1024 * 1024)))
        XCTAssertThrowsError(try ProducerConfiguration(
            buffer: BufferConfiguration(maxBytes: 256 * 1024 * 1024 + 1))) { error in
            assertConfigurationError(error, containing: "maxBytes")
        }
    }

    func testInvalidSendConcurrency() {
        XCTAssertThrowsError(try ProducerConfiguration(sendConcurrency: 0)) { error in
            assertConfigurationError(error, containing: "sendConcurrency")
        }
    }

    func testSenderConcurrencyUpperBound() throws {
        XCTAssertNoThrow(try ProducerConfiguration(sendConcurrency: 8))
        XCTAssertThrowsError(try ProducerConfiguration(sendConcurrency: 9)) { error in
            assertConfigurationError(error, containing: "sendConcurrency")
        }
    }

    func testResourceBoundsAreRevalidatedAfterMutationAtOpen() async throws {
        var bufferConfiguration = try ProducerConfiguration()
        bufferConfiguration.buffer.maxBytes = 256 * 1024 * 1024 + 1
        let bufferAdapter = RecordingAdapter()
        do {
            _ = try await Producer.open(
                adapter: bufferAdapter,
                configuration: bufferConfiguration,
                credentials: .testing)
            XCTFail("expected mutated maxBytes to fail at open")
        } catch let error as ProducerError {
            assertConfigurationError(error, containing: "maxBytes")
        }
        XCTAssertEqual(bufferAdapter.openCallCount, 0)

        var concurrencyConfiguration = try ProducerConfiguration()
        concurrencyConfiguration.sendConcurrency = 9
        let concurrencyAdapter = RecordingAdapter()
        do {
            _ = try await Producer.open(
                adapter: concurrencyAdapter,
                configuration: concurrencyConfiguration,
                credentials: .testing)
            XCTFail("expected mutated sendConcurrency to fail at open")
        } catch let error as ProducerError {
            assertConfigurationError(error, containing: "sendConcurrency")
        }
        XCTAssertEqual(concurrencyAdapter.openCallCount, 0)
    }

    func testInvalidTimeouts() {
        XCTAssertThrowsError(try ProducerConfiguration(connectTimeout: 0)) { error in
            assertConfigurationError(error, containing: "connectTimeout")
        }
        XCTAssertThrowsError(try ProducerConfiguration(requestTimeout: -1)) { error in
            assertConfigurationError(error, containing: "requestTimeout")
        }
    }

    func testEmptyMetadataAccepted() throws {
        for metadata in [
            ProducerMetadata(source: ""),
            ProducerMetadata(source: "", fileName: "", tags: [:]),
            ProducerMetadata(source: "", fileName: "", tags: ["": ""]),
        ] {
            let config = try ProducerConfiguration(metadata: metadata)
            XCTAssertEqual(config.metadata, metadata)
        }
    }

    func testMetadataEmbeddedNULRejected() {
        let cases = [
            ProducerMetadata(source: "iOS\0suffix"),
            ProducerMetadata(fileName: "file\0name"),
            ProducerMetadata(tags: ["key\0suffix": "value"]),
            ProducerMetadata(tags: ["key": "value\0suffix"]),
        ]
        for metadata in cases {
            XCTAssertThrowsError(try ProducerConfiguration(metadata: metadata)) { error in
                assertConfigurationError(error, containing: "NUL")
            }
        }
    }

    func testMaxLogAgeAcceptsZeroAndRepresentableWholeSeconds() throws {
        let overflowBoundary = Double(Int64.max) / 1_000
        for value in [0.0, 1.0, overflowBoundary.nextDown] {
            let configuration = try ProducerConfiguration(maxLogAge: value)
            XCTAssertEqual(configuration.maxLogAge, value)
            XCTAssertEqual(try configuration.validatedForOpen(requireDestination: false).maxLogAge, value)
        }
    }

    func testMaxLogAgeRejectsInvalidValuesAtInitializationAndOpen() throws {
        let overflowBoundary = Double(Int64.max) / 1_000
        for value in [-1.0, -0.5, Double.nan, .infinity, -.infinity, 1.5, overflowBoundary] {
            XCTAssertThrowsError(try ProducerConfiguration(maxLogAge: value), "value: \(value)") { error in
                assertConfigurationError(error, containing: "maxLogAge")
            }

            var configuration = try ProducerConfiguration()
            configuration.maxLogAge = value
            XCTAssertThrowsError(
                try configuration.validatedForOpen(requireDestination: false), "value: \(value)"
            ) { error in
                assertConfigurationError(error, containing: "maxLogAge")
            }
        }
    }

    // MARK: - producerID

    func testValidProducerIDAccepted() throws {
        XCTAssertNoThrow(
            try ProducerConfiguration(producerID: "abc-DEF_1.2.3"))
        XCTAssertNoThrow(
            try ProducerConfiguration(producerID: String(repeating: "a", count: 64)))
    }

    func testEmptyProducerIDRejected() {
        XCTAssertThrowsError(try ProducerConfiguration(producerID: "")) { error in
            assertConfigurationError(error, containing: "producerID")
        }
    }

    func testProducerIDInvalidCharactersRejected() {
        for bad in ["bad id", "bad/id", "bad:id", "bad#id", "中国"] {
            XCTAssertThrowsError(try ProducerConfiguration(producerID: bad)) { error in
                assertConfigurationError(error, containing: "producerID")
            }
        }
    }

    func testProducerIDTooLongRejected() {
        XCTAssertThrowsError(
            try ProducerConfiguration(producerID: String(repeating: "a", count: 65))
        ) { error in
            assertConfigurationError(error, containing: "producerID")
        }
    }

    func testWALPersistenceRequiresProducerID() {
        for mode in [Persistence.buffered, .sync] {
            XCTAssertThrowsError(try ProducerConfiguration(persistence: mode)) { error in
                assertConfigurationError(error, containing: "producerID")
            }
        }
    }

    func testMemoryPersistenceDoesNotRequireProducerID() throws {
        XCTAssertNoThrow(try ProducerConfiguration(persistence: .memory))
        XCTAssertNoThrow(try ProducerConfiguration(persistence: .disabled))
    }

    func testWALPersistenceWithProducerIDAccepted() throws {
        for mode in [Persistence.buffered, .sync] {
            XCTAssertNoThrow(
                try ProducerConfiguration(persistence: mode, producerID: "p1"))
        }
    }

    func testDotProducerIDsRejectedLikeStorageDirectory() {
        for invalid in [".", ".."] {
            XCTAssertThrowsError(try ProducerConfiguration(
                persistence: .buffered,
                producerID: invalid)) { error in
                assertConfigurationError(error, containing: "producerID")
            }
        }
    }

    func testBlockTimeoutIsValidatedOnlyWhenBlocking() throws {
        XCTAssertNoThrow(try ProducerConfiguration(
            buffer: BufferConfiguration(fullPolicy: .reject, blockTimeout: 0)))
        XCTAssertNoThrow(try ProducerConfiguration(
            buffer: BufferConfiguration(fullPolicy: .reject, blockTimeout: -1)))
        XCTAssertThrowsError(try ProducerConfiguration(
            buffer: BufferConfiguration(fullPolicy: .block, blockTimeout: 0))) { error in
            assertConfigurationError(error, containing: "blockTimeout")
        }
        XCTAssertThrowsError(try ProducerConfiguration(
            buffer: BufferConfiguration(fullPolicy: .block, blockTimeout: 0.0005))) { error in
            assertConfigurationError(error, containing: "millisecond")
        }
    }

    func testTimeIntervalsMustBeFiniteAndRepresentable() {
        XCTAssertThrowsError(try ProducerConfiguration(connectTimeout: .infinity)) { error in
            assertConfigurationError(error, containing: "finite")
        }
        XCTAssertThrowsError(try ProducerConfiguration(requestTimeout: .nan)) { error in
            assertConfigurationError(error, containing: "finite")
        }
        XCTAssertThrowsError(try ProducerConfiguration(
            connectTimeout: TimeInterval(Int32.max) / 1_000 + 0.001)) { error in
            assertConfigurationError(error, containing: "Int32")
        }
        XCTAssertThrowsError(try ProducerConfiguration(
            batch: BatchConfiguration(linger: 0.0005))) { error in
            assertConfigurationError(error, containing: "millisecond")
        }
    }

    func testWholeMillisecondValuesTolerateFloatingPointRepresentationNoise() {
        XCTAssertNoThrow(try ProducerConfiguration(
            batch: BatchConfiguration(linger: 2.007),
            buffer: BufferConfiguration(fullPolicy: .block, blockTimeout: 1.001),
            connectTimeout: 1.003,
            requestTimeout: 2.011))
    }

    // MARK: - URLSession normalization

    func testBackgroundURLSessionConfigurationIsRejectedAtInitialization() {
        let sessionConfig = URLSessionConfiguration.background(withIdentifier: "tls.test.background-init")

        XCTAssertThrowsError(try ProducerConfiguration(urlSessionConfiguration: sessionConfig)) { error in
            assertConfigurationError(error, containing: "background")
        }
    }

    func testBackgroundURLSessionConfigurationReplacementIsRejectedAtOpen() async throws {
        var configuration = try ProducerConfiguration(destination: Destination(
            endpoint: "https://tls-test.example", region: "cn-beijing",
            projectID: "project", topicID: "topic"))
        configuration.urlSessionConfiguration = .background(withIdentifier: "tls.test.background-open")

        do {
            let producer = try await Producer.open(configuration: configuration, credentials: .testing)
            try await producer.close(timeout: 1)
            XCTFail("expected a background session configuration to fail at open")
        } catch let error as ProducerError {
            assertConfigurationError(error, containing: "background")
        }
    }

    func testCallerURLSessionConfigurationIsSanitized() throws {
        let sessionConfig = URLSessionConfiguration.ephemeral
        sessionConfig.urlCache = URLCache(memoryCapacity: 1024, diskCapacity: 1024, diskPath: nil)
        sessionConfig.httpCookieStorage = HTTPCookieStorage.shared
        sessionConfig.urlCredentialStorage = URLCredentialStorage.shared
        sessionConfig.httpShouldSetCookies = true

        let config = try ProducerConfiguration(urlSessionConfiguration: sessionConfig)
        XCTAssertNil(config.urlSessionConfiguration.urlCache)
        XCTAssertNil(config.urlSessionConfiguration.httpCookieStorage)
        XCTAssertNil(config.urlSessionConfiguration.urlCredentialStorage)
        XCTAssertFalse(config.urlSessionConfiguration.httpShouldSetCookies)
    }

    func testCallerURLSessionConfigurationIsNotMutated() throws {
        // The caller's configuration instance is copied
        // before sanitization; the original must remain untouched.
        let sessionConfig = URLSessionConfiguration.ephemeral
        let cache = URLCache(memoryCapacity: 1024, diskCapacity: 1024, diskPath: nil)
        sessionConfig.urlCache = cache
        sessionConfig.httpShouldSetCookies = true

        _ = try ProducerConfiguration(urlSessionConfiguration: sessionConfig)

        XCTAssertIdentical(sessionConfig.urlCache, cache)
        XCTAssertTrue(sessionConfig.httpShouldSetCookies)
    }

    // MARK: - Helpers

    private func assertConfigurationError(
        _ error: Error,
        containing fragment: String,
        file: StaticString = #filePath,
        line: UInt = #line
    ) {
        guard case ProducerError.configuration(let reason) = error else {
            XCTFail("expected .configuration, got \(error)", file: file, line: line)
            return
        }
        XCTAssertTrue(
            reason.contains(fragment),
            "reason '\(reason)' should contain '\(fragment)'",
            file: file,
            line: line)
    }
}
