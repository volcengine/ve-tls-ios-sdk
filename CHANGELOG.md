# Changelog

VolcengineTLSProducer 的重要用户可见变更记录在此文件中。

## 2.0.5

- 集成 C Core `v0.3.7`（提交 `65ae8d7911d9a8618f69b0ae464eea9db149b484`），引入 PutLogs Protobuf 端到端完整性加固（全链路增量 CRC32、压缩前原始正文复核、严格 Protobuf 整包校验、发送/重试前 `wire_md5` 复核及持久化损坏批次 WAL 重读重建）。
- 修复 C Core `v0.3.7` 新增本地完整性错误码的错误映射：`InvalidProtobuf` / `PayloadIntegrityFailed` 归类为 `ProducerError.internal`，`WalRereadFailed` / `WalRecordMismatch` 归类为 `ProducerError.persistence`，不再落入 `ProducerError.transport`。
- 在 Swift `ProducerConfiguration` 与 Objective-C `TLSProducerConfiguration` 新增可选 `rewriteLogTimeToSendTime`（默认 `false` / `NO`），开启后在每次 `PutLogs` 发送尝试前（含重试与 WAL 恢复）将外发 `Log.Time` 与 `earliest-log-time` / `latest-log-time` 改写为发送时刻客户端时间，不修改 WAL 原帧和业务字段。
- 同步 podspec 版本与请求 `User-Agent` 为 `volc-tls-ios/producer/v2.0.5`。

## 2.0.4

- 集成 C Core `v0.3.6`，分批恢复 WAL 积压，在已打开的 Producer 中继续读取遇到临时错误的 WAL。
- 改善 WAL 空间回收和写入失败后的记录 ID 处理。已完整写出但同步暂时失败的记录，恢复同步后可按原 ID 补传。
- 已落盘的日志遇到一次封包内存分配失败后可继续补传。旧格式的 Raw 和键值记录按各自格式恢复。

## 2.0.3

- 集成 C Core `v0.3.5`。
- 修复 WAL 确认存在缺口时，已确认日志在重启后被重复恢复的问题。修复 WAL 记录编号复用可能导致新日志被跳过的问题。
- `maxLogAge` 默认改为 0，WAL 恢复时保留原始事件时间。显式设置正整数秒时，仍按 `expiredLogPolicy` 处理过期记录。
- 修复 `maxLogAge` 上界因浮点舍入放过 64 位毫秒溢出的配置校验问题。
- `urlSessionConfiguration` 传入 `.background` 时，在打开 Producer 前返回配置错误。请使用 `.default` 或 `.ephemeral`。

## 2.0.2 — 2026-10-20

- Core 来源切换为已发布的 `v0.3.4`，移除临时交付策略补丁；登记正式 tag 的来源提交与文件校验值。
- 修复 WAL 接管时旧 owner 续租、写入、确认及关闭清理的隔离竞态；每实例随机 owner 防止租约重建与时钟回拨导致身份复用；升级时须先停止旧实例。
- iOS 持久化复用已有目录独占约束，在 Core 实例存活期间持续持有 `lease.lock`，省去逐条文件锁及租约读取；保留实例互斥、周期心跳、关闭恢复保护和 fork 继承拒绝。C SDK 公开 API 的逐操作隔离及接管语义不变。
- 对齐 Android 的默认重试预算和退避策略，公开重试配置，并分别处理整次请求截止和网络空闲超时。
- 为暂态 HTTP 408/499 及限定错误码的 HTTP 400 提供可配置的重试分类。
- 新增独立的可选内存重试保留周期，默认关闭；进程退出后的恢复仍依赖持久化。
- 新增 Swift / Objective-C `diagnosticHandler` 文本回调，复用结构化诊断事件，支持等级过滤、独立有界队列、脱敏和周期汇总；App 可将回调写入自己的文件 logger。
- 精简诊断文本中的空值字段，增加每实例的重复故障合并和独立等级条数/字节限额；App 仍须配置文件轮转和总容量。
- 统一 Core 跨重试周期的诊断耗时口径，补齐真实 sender 保留/关闭回归，并明确内存保留与 WAL 的 close 边界。
- 补充交付策略、诊断 on/off 行为对照及外部包集成回归；最低系统及真实网络的未完成验收见[验收记录](docs/ios-diagnostic-handler-validation.md)。
- 同步 podspec 版本、请求 `User-Agent` 和诊断 `sdk_version` 为 `2.0.2`；GitHub tag 为 `v2.0.2`。CocoaPods 可通过该 Git tag 接入，Specs 源安装需单独发布 podspec，详见[安装说明](docs/getting-started/installation.md)。

发布内容和升级要点见 [2.0.2 发布说明](docs/releases/2.0.2.md)。历史验证结果及未完成范围仍按[验收记录](docs/ios-diagnostic-handler-validation.md)保留。

## 2.0.1

- 修复 CocoaPods 接入时 module map 文件缺失导致的编译失败。
- 修复 SDK 路径包含空格时的 CocoaPods 编译失败。
- 请求 `User-Agent` 更新为 `volc-tls-ios/producer/v2.0.1`。

## 2.0.0 — 2026-09-07

### Added

- 提供 Swift 和 Objective-C Producer 接口，支持创建、写入、更新凭证、更新目标和关闭。
- 支持日志批处理、LZ4 压缩、并发发送、失败重试和异步发送结果回调。
- 支持 memory、buffered 和 sync 持久化模式，以及进程重启后的 WAL 恢复。
- 支持运行时原子更新 AK/SK/STS 凭证和发送目标。
- 支持 Swift Package Manager 和 CocoaPods，最低系统版本为 iOS 13、Intel Mac 的
  macOS 10.15，以及 Apple Silicon Mac 的 macOS 11.0。
- 随 SDK 提供 Privacy Manifest 和 Swift 示例 App。
- 原生支持 macOS arm64 和 x86_64；macOS 默认关闭 iOS 生命周期处理，默认
  `metadata.source` 为 `"macOS"`。

### Behavior

- 日志组 metadata 支持空 `source`、空或省略的 `fileName`，以及空 tags。
- Producer 采用 at-least-once 交付语义；重试、恢复或响应丢失可能产生重复日志。
- `add` 成功只表示日志达到所选模式的本地接收边界，不表示服务端已经接收。
- `close` 成功表示本地发送线程已安全停止，不表示全部日志已经远端送达。
- HashKey 使用 32 位小写十六进制半开区间
  `[00000000000000000000000000000000, ffffffffffffffffffffffffffffffff)`。
- 时间戳保留 Unix epoch 毫秒及该毫秒之后的纳秒余数。
- `region`、`projectID` 和 `topicID` 拒绝首尾空白，避免配置在服务端才延迟失败。
- 单批原始日志数据最大可配置为 9.5 MiB，为服务端 10 MB 请求上限预留协议开销。
- iOS 自动生命周期处理仅提供尽力而为的封批与唤醒；正常、可控退出应显式调用
  `close(timeout:)`，异常终止后的恢复依赖持久化模式。

### Security and reliability

- 基于 C SDK v0.3.2，包含持久化、内存分配失败和队列恢复修复。
- endpoint 只接受 HTTPS origin，并拒绝不安全的 redirect。
- 默认不记录凭证、Authorization、请求体或响应体。
- 持久化文件位于 Application Support 并排除备份；iOS 额外使用 Data Protection。
- 内存分配、存储和发送失败通过同步错误或批次回调报告；未确认的持久化数据可在后续恢复。
- 持久化写入抛错后仍可能在恢复时发送，详见[持久化与恢复](docs/guides/persistence-and-recovery.md)。

### Compatibility

- Producer 使用 `v2.0.x` 主线；原有 TLS iOS SDK 继续使用 `v1.x` 兼容路线，旧版入口与
  `legacy/1.x` 维护分支说明见[迁移文档](docs/migration/v1-to-v2.md)。
- Producer v2 只提供日志上传能力，不提供查询、消费或管理接口。
