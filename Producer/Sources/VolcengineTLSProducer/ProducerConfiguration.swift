//
//  ProducerConfiguration.swift
//  VolcengineTLSProducer
//
//  Producer configuration.
//

import Foundation

/// Policy when the in-memory buffer is full.
public enum BufferFullPolicy: Equatable, Sendable {
    /// Do not wait for memory space: `add` throws `.bufferFull`.
    /// Persistent admission can still perform WAL I/O before this error;
    /// `.reject` does not make disk operations non-blocking.
    case reject
    /// Block the calling thread until space is available. Must not be used
    /// on the main thread.
    case block
}

/// Compression algorithm for outgoing batches.
public enum Compression: Equatable, Sendable {
    case disabled
    case lz4
}

/// Persistence mode for admitted logs.
public enum Persistence: Equatable, Sendable {
    /// No persistence; logs live in memory only.
    case disabled
    /// In-memory durability class (explicit alias of `.disabled` semantics).
    /// This mode does not create a directory and does not require a
    /// `producerID`.
    case memory
    /// Buffered WAL: writes are buffered; crash/power-loss boundaries apply.
    case buffered
    /// Sync WAL: every admission waits for the WAL sync. Must not be used
    /// on the main thread.
    case sync
}

/// Policy for WAL records older than a positive `maxLogAge` during recovery.
public enum ExpiredLogPolicy: Equatable, Sendable {
    /// Rewrite the timestamp to the current time before sending.
    case rewriteTimestamp
    /// Drop the expired log.
    case drop
}

/// Policy for 401/403 (unauthorized) responses.
public enum UnauthorizedPolicy: Equatable, Sendable {
    /// Retain the data and suspend delivery until credentials are updated.
    case retain
    /// Drop the data after an explicit unauthorized response.
    case drop
}

/// Batching thresholds.
public struct BatchConfiguration: Equatable, Sendable {
    /// Max logs per batch. Default 1024.
    public var maxLogCount: Int
    /// Max uncompressed bytes per batch. Default 1 MiB.
    /// The configurable ceiling is 9.5 MiB, retaining headroom below the
    /// service's absolute 10 MB request limit.
    public var maxRawBytes: Int
    /// Max wait before sealing a non-empty batch. Default 3 s.
    public var linger: TimeInterval

    public init(maxLogCount: Int = 1024,
                maxRawBytes: Int = 1024 * 1024,
                linger: TimeInterval = 3) {
        self.maxLogCount = maxLogCount
        self.maxRawBytes = maxRawBytes
        self.linger = linger
    }
}

/// In-memory buffer limits.
public struct BufferConfiguration: Equatable, Sendable {
    /// Max buffered bytes across all pending batches. Default 64 MiB,
    /// maximum 256 MiB per producer.
    public var maxBytes: Int
    /// Behavior when the buffer is full. Default `.reject`.
    public var fullPolicy: BufferFullPolicy

    /// Maximum time a `.block` admission may wait for buffer space. The
    /// timeout is bounded and expressed in whole milliseconds. It is ignored
    /// for `.reject`.
    public var blockTimeout: TimeInterval

    public init(maxBytes: Int = 64 * 1024 * 1024,
                fullPolicy: BufferFullPolicy = .reject,
                blockTimeout: TimeInterval = 1) {
        self.maxBytes = maxBytes
        self.fullPolicy = fullPolicy
        self.blockTimeout = blockTimeout
    }
}

/// Build-time configuration for a `Producer`. Frozen at `open` time.
///
/// The initializer validates all locally complete fields, and
/// `Producer.open` revalidates an immutable snapshot including
/// the destination and credentials. Validation throws the first applicable
/// public `ProducerError`.
/// The value is `Sendable`; callers may pass a copied configuration across
/// tasks. As with any mutable value, do not concurrently mutate the same
/// variable while another task is reading it for `Producer.open`.
public struct ProducerConfiguration: Sendable {

    /// Public upper bounds for one batch.
    internal static let maxBatchLogCount = 10_000
    internal static let maxBatchRawBytes = 19 * 512 * 1024
    internal static let maxBufferBytes = 256 * 1024 * 1024
    internal static let maxSendConcurrency = 8

    internal static let unsupportedBackgroundSessionReason =
        "urlSessionConfiguration does not support background sessions. Use .default or .ephemeral."

    public var batch: BatchConfiguration
    public var buffer: BufferConfiguration
    /// Number of Core sender threads. Valid range: 1...8.
    public var sendConcurrency: Int
    public var compression: Compression
    public var persistence: Persistence
    /// Compatibility hint. NSURLSession cannot enforce an independent TCP
    /// connect deadline; this must not override `requestIdleTimeout`.
    public var connectTimeout: TimeInterval
    /// Whole-attempt safety deadline, further limited by the retry budget.
    public var requestTimeout: TimeInterval
    /// URLSession idle timeout, reset by network loading activity.
    public var requestIdleTimeout: TimeInterval
    public var retry: RetryConfiguration
    /// Opt-in memory retention across retry cycles, from the first attempt.
    /// Zero disables it. It uses the same buffer and cannot survive app exit.
    /// Persistent batches already retain retryable failures in WAL.
    public var memoryRetryRetention: TimeInterval
    /// Structured diagnostics on an SDK-owned, bounded serial diagnostic queue.
    public var onDiagnostic: (@Sendable (ProducerDiagnostic) -> Void)?
    public var diagnosticLogLevel: ProducerDiagnosticLogLevel
    /// Best-effort text output with per-instance rate/byte limits and repeated-error coalescing.
    /// App-owned loggers must also bound total file size; typed diagnostics are unaffected.
    public var diagnosticHandler: (@Sendable (ProducerDiagnosticLogLevel, String) -> Void)?
    internal var diagnosticEmitter: DiagnosticEmitter?
    public var metadata: ProducerMetadata
    /// Maximum WAL age in whole seconds during recovery. The default, zero,
    /// disables expiration and preserves the original event timestamp.
    public var maxLogAge: TimeInterval
    public var expiredLogPolicy: ExpiredLogPolicy
    /// When `true`, rewrites each outgoing batch's protobuf `Log.Time` and
    /// batch time-window headers to the client's current time before every
    /// `PutLogs` attempt (including retries and WAL recovery) without mutating
    /// WAL frames or business key/value fields. Default: `false`.
    public var rewriteLogTimeToSendTime: Bool
    public var unauthorizedPolicy: UnauthorizedPolicy

    /// Serial utility queue used to deliver `onSendResult` handlers.
    /// Default: SDK-owned queue labeled `com.volcengine.tls.producer.callback`.
    public var callbackQueue: DispatchQueue

    /// URL session configuration. Default is `.ephemeral` (no on-disk
    /// cache/cookie/credential store). The initializer defensively clears
    /// `urlCache`, `httpCookieStorage`, `urlCredentialStorage`, and disables
    /// automatic cookies even for caller-supplied configurations.
    /// Only default and ephemeral sessions are supported.
    public var urlSessionConfiguration: URLSessionConfiguration

    /// Whether the SDK manages iOS app lifecycle notifications (background
    /// flushing and foreground retry). Default: `true` in iOS app processes,
    /// `false` in iOS app extensions and on macOS. This setting has no effect
    /// on macOS. It does not close the producer or guarantee background
    /// delivery.
    public var automaticLifecycleHandling: Bool

    /// Optional stable producer identifier. Required when `persistence` is
    /// `.buffered` or `.sync`. Allowed characters: `[A-Za-z0-9._-]`, max 64
    /// UTF-8 bytes.
    public var producerID: String?

    /// The send target (endpoint/region/project/topic). Required by public
    /// `Producer.open`; the internal injected-adapter entry point may omit it
    /// for tests. Use `updateDestination` to change it after `open`.
    public var destination: Destination?

    public init(
        batch: BatchConfiguration = BatchConfiguration(),
        buffer: BufferConfiguration = BufferConfiguration(),
        sendConcurrency: Int = 1,
        compression: Compression = .lz4,
        persistence: Persistence = .disabled,
        connectTimeout: TimeInterval = 10,
        requestTimeout: TimeInterval = 90,
        requestIdleTimeout: TimeInterval = 50,
        retry: RetryConfiguration = RetryConfiguration(),
        memoryRetryRetention: TimeInterval = 0,
        onDiagnostic: (@Sendable (ProducerDiagnostic) -> Void)? = nil,
        diagnosticLogLevel: ProducerDiagnosticLogLevel = .info,
        diagnosticHandler: (@Sendable (ProducerDiagnosticLogLevel, String) -> Void)? = nil,
        metadata: ProducerMetadata = ProducerMetadata(),
        maxLogAge: TimeInterval = 0,
        expiredLogPolicy: ExpiredLogPolicy = .rewriteTimestamp,
        rewriteLogTimeToSendTime: Bool = false,
        unauthorizedPolicy: UnauthorizedPolicy = .retain,
        callbackQueue: DispatchQueue = DispatchQueue(
            label: "com.volcengine.tls.producer.callback",
            qos: .utility),
        urlSessionConfiguration: URLSessionConfiguration = .ephemeral,
        automaticLifecycleHandling: Bool = ProducerConfiguration.defaultAutomaticLifecycleHandling(),
        producerID: String? = nil,
        destination: Destination? = nil
    ) throws {
        // --- validation -------------------------------------------------
        guard batch.maxLogCount > 0 else {
            throw ProducerError.configuration("batch.maxLogCount must be greater than 0")
        }
        guard batch.maxLogCount <= Self.maxBatchLogCount else {
            throw ProducerError.configuration(
                "batch.maxLogCount must be at most \(Self.maxBatchLogCount)")
        }
        guard batch.maxRawBytes > 0 else {
            throw ProducerError.configuration("batch.maxRawBytes must be greater than 0")
        }
        guard batch.maxRawBytes <= Self.maxBatchRawBytes else {
            throw ProducerError.configuration(
                "batch.maxRawBytes must be at most \(Self.maxBatchRawBytes) bytes")
        }
        try Self.validateMilliseconds(
            batch.linger,
            name: "batch.linger",
            allowZero: true)
        guard buffer.maxBytes > 0 else {
            throw ProducerError.configuration("buffer.maxBytes must be greater than 0")
        }
        guard buffer.maxBytes <= Self.maxBufferBytes else {
            throw ProducerError.configuration(
                "buffer.maxBytes must be at most \(Self.maxBufferBytes) bytes")
        }
        if buffer.fullPolicy == .block {
            try Self.validateMilliseconds(
                buffer.blockTimeout,
                name: "buffer.blockTimeout",
                allowZero: false)
        } else if !buffer.blockTimeout.isFinite {
            throw ProducerError.configuration("buffer.blockTimeout must be finite")
        }
        guard sendConcurrency > 0 else {
            throw ProducerError.configuration("sendConcurrency must be greater than 0")
        }
        guard sendConcurrency <= Self.maxSendConcurrency else {
            throw ProducerError.configuration(
                "sendConcurrency must be at most \(Self.maxSendConcurrency)")
        }
        try Self.validateMilliseconds(
            connectTimeout,
            name: "connectTimeout",
            allowZero: false)
        try Self.validateMilliseconds(
            requestTimeout,
            name: "requestTimeout",
            allowZero: false)
        try Self.validateMilliseconds(requestIdleTimeout, name: "requestIdleTimeout", allowZero: false)
        try retry.validate()
        try Self.validateMilliseconds(memoryRetryRetention, name: "memoryRetryRetention", allowZero: true)
        try metadata.validate()
        try Self.validateWholeSeconds(maxLogAge, name: "maxLogAge")

        if let producerID = producerID {
            try Self.validateProducerID(producerID)
        }

        if (persistence == .buffered || persistence == .sync) && producerID == nil {
            throw ProducerError.configuration(
                "producerID is required when persistence is .buffered or .sync")
        }

        // --- normalization ----------------------------------------------
        let sanitizedSessionConfiguration = try Self.validatedSessionConfiguration(urlSessionConfiguration)

        self.batch = batch
        self.buffer = buffer
        self.sendConcurrency = sendConcurrency
        self.compression = compression
        self.persistence = persistence
        self.connectTimeout = connectTimeout
        self.requestTimeout = requestTimeout
        self.requestIdleTimeout = requestIdleTimeout
        self.retry = retry
        self.memoryRetryRetention = memoryRetryRetention
        self.onDiagnostic = onDiagnostic
        self.diagnosticLogLevel = diagnosticLogLevel
        self.diagnosticHandler = diagnosticHandler
        self.diagnosticEmitter = nil
        self.metadata = metadata
        self.maxLogAge = maxLogAge
        self.expiredLogPolicy = expiredLogPolicy
        self.rewriteLogTimeToSendTime = rewriteLogTimeToSendTime
        self.unauthorizedPolicy = unauthorizedPolicy
        self.callbackQueue = callbackQueue
        self.urlSessionConfiguration = sanitizedSessionConfiguration
        self.automaticLifecycleHandling = automaticLifecycleHandling
        self.producerID = producerID
        self.destination = destination
    }

    /// Platform default for automatic lifecycle handling. iOS app extensions
    /// carry an `NSExtension` key in their Info.plist. Native macOS processes
    /// do not use UIApplication lifecycle notifications, so the default is
    /// always `false` there. No UIKit or AppKit dependency.
    public static func defaultAutomaticLifecycleHandling() -> Bool {
#if os(iOS)
        return Bundle.main.infoDictionary?["NSExtension"] == nil
#else
        return false
#endif
    }

    // MARK: - Open-time validation

    /// Re-validates mutable public fields at the open boundary and returns a
    /// defensive copy. The public initializer is intentionally source
    /// compatible and cannot prevent callers from mutating `public var`
    /// fields after construction, so this check must run immediately before
    /// any adapter or network work.
    internal func validatedForOpen(requireDestination: Bool) throws -> ProducerConfiguration {
        guard batch.maxLogCount > 0 else {
            throw ProducerError.configuration("batch.maxLogCount must be greater than 0")
        }
        guard batch.maxLogCount <= Self.maxBatchLogCount else {
            throw ProducerError.configuration(
                "batch.maxLogCount must be at most \(Self.maxBatchLogCount)")
        }
        guard batch.maxRawBytes > 0 else {
            throw ProducerError.configuration("batch.maxRawBytes must be greater than 0")
        }
        guard batch.maxRawBytes <= Self.maxBatchRawBytes else {
            throw ProducerError.configuration(
                "batch.maxRawBytes must be at most \(Self.maxBatchRawBytes) bytes")
        }
        try Self.validateMilliseconds(batch.linger, name: "batch.linger", allowZero: true)

        guard buffer.maxBytes > 0 else {
            throw ProducerError.configuration("buffer.maxBytes must be greater than 0")
        }
        guard buffer.maxBytes <= Self.maxBufferBytes else {
            throw ProducerError.configuration(
                "buffer.maxBytes must be at most \(Self.maxBufferBytes) bytes")
        }
        if buffer.fullPolicy == .block {
            try Self.validateMilliseconds(
                buffer.blockTimeout,
                name: "buffer.blockTimeout",
                allowZero: false)
        } else if !buffer.blockTimeout.isFinite {
            throw ProducerError.configuration("buffer.blockTimeout must be finite")
        }

        guard sendConcurrency > 0 else {
            throw ProducerError.configuration("sendConcurrency must be greater than 0")
        }
        guard sendConcurrency <= Self.maxSendConcurrency else {
            throw ProducerError.configuration(
                "sendConcurrency must be at most \(Self.maxSendConcurrency)")
        }
        try Self.validateMilliseconds(connectTimeout, name: "connectTimeout", allowZero: false)
        try Self.validateMilliseconds(requestTimeout, name: "requestTimeout", allowZero: false)
        try Self.validateMilliseconds(requestIdleTimeout, name: "requestIdleTimeout", allowZero: false)
        try retry.validate()
        try Self.validateMilliseconds(memoryRetryRetention, name: "memoryRetryRetention", allowZero: true)
        try metadata.validate()
        try Self.validateWholeSeconds(maxLogAge, name: "maxLogAge")

        if let producerID = producerID {
            try Self.validateProducerID(producerID)
        }
        if (persistence == .buffered || persistence == .sync) && producerID == nil {
            throw ProducerError.configuration(
                "producerID is required when persistence is .buffered or .sync")
        }

        if let destination = destination {
            try destination.validate()
        } else if requireDestination {
            throw ProducerError.configuration("destination is required")
        }

        var validated = self
        validated.urlSessionConfiguration = try Self.validatedSessionConfiguration(urlSessionConfiguration)
        return validated
    }

    /// Validates a timeout represented as signed 32-bit milliseconds.
    /// `allowZero` is used for close and linger;
    /// send/connect/block timeouts require at least one millisecond.
    internal static func validateMilliseconds(
        _ value: TimeInterval,
        name: String,
        allowZero: Bool
    ) throws {
        guard value.isFinite else {
            throw ProducerError.configuration("\(name) must be finite")
        }
        guard allowZero ? value >= 0 : value > 0 else {
            let bound = allowZero ? "greater than or equal to 0" : "greater than 0"
            throw ProducerError.configuration("\(name) must be \(bound)")
        }

        let milliseconds = value * 1_000
        guard milliseconds.isFinite else {
            throw ProducerError.configuration("\(name) exceeds the supported millisecond range")
        }
        if !allowZero && milliseconds < 1 {
            throw ProducerError.configuration("\(name) must be at least 1 millisecond")
        }
        guard milliseconds <= Double(Int32.max) else {
            throw ProducerError.configuration(
                "\(name) exceeds the supported Int32 millisecond range")
        }
        // The bridge currently casts to int32_t rather than explicitly
        // rounding. Reject a fractional millisecond so it cannot silently
        // become zero or a different timeout.
        let roundedMilliseconds = milliseconds.rounded()
        let tolerance = max(milliseconds.ulp, roundedMilliseconds.ulp) * 2
        guard abs(milliseconds - roundedMilliseconds) <= tolerance else {
            throw ProducerError.configuration(
                "\(name) must be representable in whole milliseconds")
        }
    }

    /// `maxLogAge` is passed as whole seconds to the ObjC bridge and then as
    /// signed 64-bit milliseconds. Reject fractional seconds and values
    /// that would overflow either conversion.
    private static func validateWholeSeconds(
        _ value: TimeInterval,
        name: String
    ) throws {
        guard value.isFinite else {
            throw ProducerError.configuration("\(name) must be finite")
        }
        guard value >= 0 else {
            throw ProducerError.configuration("\(name) must be non-negative")
        }
        guard value.rounded() == value else {
            throw ProducerError.configuration("\(name) must be representable in whole seconds")
        }
        // Double rounds this boundary up to the next representable integer;
        // that value already exceeds the bridge's Int64.max / 1_000 limit.
        guard value < Double(Int64.max) / 1_000 else {
            throw ProducerError.configuration(
                "\(name) exceeds the supported integer millisecond range")
        }
    }

    private static func validateProducerID(_ producerID: String) throws {
        guard !producerID.isEmpty else {
            throw ProducerError.configuration("producerID must not be empty")
        }
        guard producerID != "." && producerID != ".." else {
            throw ProducerError.configuration("producerID must not be \".\" or \"..\"")
        }
        let allowed = CharacterSet(
            charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
        guard producerID.unicodeScalars.allSatisfy({ allowed.contains($0) }) else {
            throw ProducerError.configuration(
                "producerID may only contain [A-Za-z0-9._-]")
        }
        guard producerID.utf8.count <= 64 else {
            throw ProducerError.configuration("producerID must be at most 64 UTF-8 bytes")
        }
    }

    private static func validatedSessionConfiguration(
        _ configuration: URLSessionConfiguration
    ) throws -> URLSessionConfiguration {
        // Copy before sanitizing so the caller's configuration stays untouched.
        guard let copy = configuration.copy() as? URLSessionConfiguration else {
            throw ProducerError.configuration("urlSessionConfiguration could not be copied")
        }
        guard copy.identifier == nil else {
            throw ProducerError.configuration(unsupportedBackgroundSessionReason)
        }
        copy.urlCache = nil
        copy.httpCookieStorage = nil
        copy.urlCredentialStorage = nil
        copy.httpShouldSetCookies = false
        return copy
    }
}

/// Immutable snapshot of a `ProducerConfiguration`, taken once at `open`.
/// Internal: the public contract is that configuration is frozen after open.
internal struct ConfigurationSnapshot {
    let batch: BatchConfiguration
    let buffer: BufferConfiguration
    let sendConcurrency: Int
    let compression: Compression
    let persistence: Persistence
    let connectTimeout: TimeInterval
    let requestTimeout: TimeInterval
    let requestIdleTimeout: TimeInterval
    let retry: RetryConfiguration
    let memoryRetryRetention: TimeInterval
    let onDiagnostic: (@Sendable (ProducerDiagnostic) -> Void)?
    let diagnosticLogLevel: ProducerDiagnosticLogLevel
    let diagnosticHandler: (@Sendable (ProducerDiagnosticLogLevel, String) -> Void)?
    let metadata: ProducerMetadata
    let maxLogAge: TimeInterval
    let expiredLogPolicy: ExpiredLogPolicy
    let rewriteLogTimeToSendTime: Bool
    let unauthorizedPolicy: UnauthorizedPolicy
    let callbackQueue: DispatchQueue
    let urlSessionConfiguration: URLSessionConfiguration
    let automaticLifecycleHandling: Bool
    let producerID: String?
    let destination: Destination?

    init(_ configuration: ProducerConfiguration) {
        self.batch = configuration.batch
        self.buffer = configuration.buffer
        self.sendConcurrency = configuration.sendConcurrency
        self.compression = configuration.compression
        self.persistence = configuration.persistence
        self.connectTimeout = configuration.connectTimeout
        self.requestTimeout = configuration.requestTimeout
        self.requestIdleTimeout = configuration.requestIdleTimeout
        self.retry = configuration.retry
        self.memoryRetryRetention = configuration.memoryRetryRetention
        self.onDiagnostic = configuration.onDiagnostic
        self.diagnosticLogLevel = configuration.diagnosticLogLevel
        self.diagnosticHandler = configuration.diagnosticHandler
        self.metadata = configuration.metadata
        self.maxLogAge = configuration.maxLogAge
        self.expiredLogPolicy = configuration.expiredLogPolicy
        self.rewriteLogTimeToSendTime = configuration.rewriteLogTimeToSendTime
        self.unauthorizedPolicy = configuration.unauthorizedPolicy
        self.callbackQueue = configuration.callbackQueue
        self.urlSessionConfiguration = configuration.urlSessionConfiguration
        self.automaticLifecycleHandling = configuration.automaticLifecycleHandling
        self.producerID = configuration.producerID
        self.destination = configuration.destination
    }
}
