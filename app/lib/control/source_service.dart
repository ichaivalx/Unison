import 'dart:async';
import 'dart:convert';
import 'dart:math';

import 'package:flutter/foundation.dart';
import 'package:unison_native/unison_native.dart';

import '../settings.dart';
import 'calibration.dart';
import 'clock.dart';
import 'console.dart';
import 'models.dart';
import 'protocol.dart';
import 'transport.dart';
import 'volume.dart';

/// 接收端某个系统输出（出声端）的延迟档案，保存在音源上
class _Endpoint {
  _Endpoint({
    this.name = '',
    this.extraUs = 0,
    this.trimUs = 0,
    BandGaps? gaps,
  }) : gaps = gaps ?? {};

  String name;

  /// 系统上报之外的额外声学延迟，校准测得
  int extraUs;

  /// 手动微调，正值更晚出声；校准该出声端时清零
  int trimUs;
  BandGaps gaps;

  _Endpoint copy() => _Endpoint(
    name: name,
    extraUs: extraUs,
    trimUs: trimUs,
    gaps: Map.of(gaps),
  );

  Map<String, Object?> toJson() => {
    'name': name,
    'extraUs': extraUs,
    'trimUs': trimUs,
    'gaps': gapsToJson(gaps),
  };

  static _Endpoint fromJson(Map json) => _Endpoint(
    name: json['name'] as String? ?? '',
    extraUs: (json['extraUs'] as num?)?.toInt() ?? 0,
    trimUs: (json['trimUs'] as num?)?.toInt() ?? 0,
    gaps: gapsFromJson(json['gaps']),
  );
}

/// 一台接收端：设置保存在音源上，连接期间另有运行状态
class _Peer {
  _Peer(
    this.id, {
    this.name = '',
    this.platform = DevicePlatform.android,
    this.receive = false,
    this.volume = VolumeSetting.initial,
    Map<String, _Endpoint>? endpoints,
    Map<String, int>? keepAwakeEndpoints,
    Map<String, int>? latencyEndpoints,
  }) : endpoints = endpoints ?? {},
       keepAwakeEndpoints = keepAwakeEndpoints ?? {},
       latencyEndpoints = latencyEndpoints ?? {};

  final String id;
  String name;
  DevicePlatform platform;
  bool receive;
  VolumeSetting volume;

  /// 各系统输出端（key 为 outputEndpoint）的延迟档案
  Map<String, _Endpoint> endpoints;

  /// 开启音箱保活的出声端 key → 间隔（秒）；关闭即移除。不在延迟档案里，校准重建或撤销档案时不受影响
  Map<String, int> keepAwakeEndpoints;

  /// 各出声端 key → 上次采用的系统输出延迟（微秒）。接收端刚开始接收、尚未测出延迟时据此切换出声端
  /// 并排程。同样不在延迟档案里，校准重建或撤销档案时不受影响
  Map<String, int> latencyEndpoints;

  Connection? connection;
  int? receiverId;
  ReceiverStats? stats;
  double? actualVolume;

  /// 当前上报的系统输出端 key 及其保持的系统输出延迟（微秒）
  String? endpointKey;
  int? heldLatencyUs;

  _Endpoint? get currentEndpoint => endpointKey == null ? null : endpoints[endpointKey];

  /// 上次下发的设置及时刻；设备回报与之一致前定期重发
  String? applied;
  int appliedAt = 0;

  /// 设备回报的实际状态：是否在接收、生效的偏移、音箱保活间隔、强制输出、已设定的音量
  bool? reportedReceiving;
  int? reportedOffsetUs;
  int? reportedKeepAwakeIntervalSec;
  bool? reportedForceOutput;
  double? reportedVolume;

  /// 设备声明支持黑屏，及回报的是否黑屏
  bool blackoutSupported = false;
  bool blackout = false;

  /// 设置已生效且同步误差持续在阈值内的起始时刻
  int? stableSince;

  /// 已收到确认当前设置生效的回报；其后回报的统计才是生效之后的
  bool confirmed = false;

  /// 设置变化或断线后清空稳定记录，从新设置生效之后重新计时
  void resetStability() {
    stableSince = null;
    confirmed = false;
  }

  Map<String, Object?> toJson() => {
    'name': name,
    'platform': platform.name,
    'receive': receive,
    'volume': volume.toJson(),
    'endpoints': {for (final MapEntry(:key, :value) in endpoints.entries) key: value.toJson()},
    'keepAwakeEndpoints': keepAwakeEndpoints,
    'latencyEndpoints': latencyEndpoints,
  };

  static _Peer fromJson(String id, Map json) => _Peer(
    id,
    name: json['name'] as String? ?? '',
    platform: DevicePlatform.values.asNameMap()[json['platform']] ?? DevicePlatform.android,
    receive: json['receive'] == true,
    volume: VolumeSetting.fromJson(json['volume']),
    endpoints: {
      if (json['endpoints'] case final Map stored)
        for (final MapEntry(:key, :value) in stored.entries)
          if (key is String && value is Map) key: _Endpoint.fromJson(value),
    },
    keepAwakeEndpoints: {
      if (json['keepAwakeEndpoints'] case final Map stored)
        for (final MapEntry(:key, :value) in stored.entries)
          if (key is String && value is int && value > 0) key: value,
    },
    latencyEndpoints: {
      if (json['latencyEndpoints'] case final Map stored)
        for (final MapEntry(:key, :value) in stored.entries)
          if (key is String && value is int) key: value,
    },
  );
}

/// 校准前的设置，用于撤销
typedef _Snapshot = ({
  Channels channels,
  Map<String, Map<String, _Endpoint>> peers,
});

/// 音源设备上的控制服务：维护全部设置与状态，接受各控制台的连接与操作
class SourceService implements Console {
  SourceService._();

  static const _peersKey = 'source.peers';
  static const _enabledKey = 'source.enabled';
  static const _networkBufferKey = 'source.networkBufferUs';
  static const _weightKey = 'band.weight';
  static const _channelsKey = 'calibration.channels';
  static const _boostKey = 'calibration.boost';
  static const _boostLevelKey = 'calibration.boostLevel';

  static const _defaultNetworkBufferUs = 30000;

  /// 同一出声端系统输出延迟的保持阈值：避免几毫秒波动引起全体重排
  static const _latencyHoldUs = 10000;

  /// 设备回报与下发不一致时，距上次下发此时间后重发
  static const _retryUs = 2000000;

  /// 校准前要求各设备同步误差持续在此范围内一段时间，超时则不校准。接收端改偏移后
  /// 按 PI 慢慢收敛（10ms 的改动约 20 秒后仍差约 2ms），超时留足收敛到 0.3ms 的时间
  static const _stableErrorUs = 300;
  static const _stableHoldUs = 2000000;
  static const _stableTimeoutUs = 60000000;

  /// 校准期间不能修改的时序设置
  static const _timing = {Command.networkBuffer, Command.trim, Command.bandWeight};

  static Future<SourceService> start() async {
    final service = SourceService._();
    await service._start();
    return service;
  }

  final _state = ValueNotifier<ConsoleState?>(null);
  final _connected = ValueNotifier(true);

  @override
  ValueListenable<ConsoleState?> get state => _state;

  @override
  ValueListenable<bool> get connected => _connected;

  @override
  String get selfId => LocalSettings.deviceId;

  @override
  bool get isSource => true;

  @override
  int localTimeOf(int sourceUs) => sourceUs;

  /// 从后台回到前台时保持常驻，使其他控制台随时能开启音源；退出后重新开启控制面
  @override
  void wake({required bool returned}) {
    if (!returned) return;
    UnisonNative.setKeepAlive(true).then((_) {
      // 音源只复用已建立的常驻服务
      if (_autoStart && _enabled) _startSource();
      _autoStart = false;
    }, onError: (_) {});
    if (_exited) {
      _exited = false;
      _transport = _newTransport();
      _transport.start().then((_) => _publish(), onError: (_) {});
    }
  }

  /// 通知上的“退出”：原生已停止音源与常驻；关闭控制面，下次启动 App 不再自动启动音源
  Future<void> _exit() async {
    if (_exited) return;
    _exited = true;
    _enabled = false;
    _prefs.setBool(_enabledKey, false);
    // 校准中退出：原生退出已清理测量，这里只阻止尚未开始的测量，并在断开前把恢复后
    // 的音量发给各设备
    if (_calibrating) _cancelled = true;
    _restoreVolumes(immediate: true);
    _links.clear();
    for (final peer in _peers.values) {
      _setEndpoint(peer, null, null);
      peer
        ..connection = null
        ..stats = null
        ..resetStability();
    }
    _publish();
    await _transport.dispose();
  }

  final _prefs = LocalSettings.prefs;
  final Map<String, _Peer> _peers = {};
  late bool _enabled = _prefs.getBool(_enabledKey) ?? false;
  late int _networkBufferUs = _prefs.getInt(_networkBufferKey) ?? _defaultNetworkBufferUs;
  late double _weight = _prefs.getDouble(_weightKey) ?? 0;
  late Channels _channels = channelsFromJson(_decode(_prefs.getString(_channelsKey)));
  late bool _boost = _prefs.getBool(_boostKey) ?? true;
  late double _boostLevel = _prefs.getDouble(_boostLevelKey) ?? 0.6;
  TimingPlan _plan = const TimingPlan(totalUs: 0, localDelayUs: 0, offsets: {});
  int? _sentNetworkBufferUs;
  int? _sentLocalDelayUs;
  int _timingFailedAt = 0;

  /// 原生校准测量期间排程冻结
  bool _planFrozen = false;

  /// 本次校准测量期间发生过出声端切换的接收端 id
  final Set<String> _endpointChanged = {};

  SourceStatus? _status;
  MediaState? _media;
  double? _volume;

  late final _volumes = VolumeSetter(onUser: _onUserVolume);

  /// 校准临时提高本机音量前的音量；未提高或期间已调整过时为 null
  double? _boostedFrom;

  /// 校准期间临时提高音量的接收端及其临时音量；期间调整过的不在其中
  final Map<String, double> _boosted = {};
  String? _error;
  CalibrationView _calibration = const CalibrationView();
  _Snapshot? _undo;
  bool _cancelled = false;

  late SourceTransport _transport = _newTransport();

  SourceTransport _newTransport() =>
      SourceTransport(onConnected: (_) {}, onMessage: _onMessage, onDisconnected: _onDisconnected);

  /// 用户从通知退出后控制面关闭，从后台回到前台时重新开启
  bool _exited = false;

  /// 已发来 hello 的连接及其设备
  final Map<Connection, _Peer> _links = {};

  Timer? _publishTimer;

  static Object? _decode(String? text) {
    if (text == null) return null;
    try {
      return jsonDecode(text);
    } catch (_) {
      return null;
    }
  }

  Future<void> _start() async {
    if (_decode(_prefs.getString(_peersKey)) case final Map stored) {
      for (final MapEntry(:key, :value) in stored.entries) {
        if (key is String && value is Map) _peers[key] = _Peer.fromJson(key, value);
      }
    }
    _plan = _computePlan();
    UnisonNative.sourceStatus.listen((status) {
      // 实际停止（如通知上停止音源、音源进程退出）：下次启动 App 不再自动启动
      if (_running && !status.running && _enabled && !_starting) {
        _enabled = false;
        _prefs.setBool(_enabledKey, false);
      }
      _status = status;
      if (status.error != null) _error = status.error;
      _syncChannelDelays();
      _publish();
    }, onError: (_) {});
    UnisonNative.mediaState.listen((media) {
      _media = media;
      _publish();
    }, onError: (_) {});
    // 通知上的“退出”：原生已停止音源，下次启动 App 不再自动启动
    UnisonNative.exitRequests.listen((_) => _exit(), onError: (_) {});
    UnisonNative.volumeChanges.listen((volume) {
      if (_volumes.isUser(volume)) {
        _onUserVolume(volume);
      } else {
        _volume = volume;
        _publish();
      }
    }, onError: (_) {});
    await _transport.start();
    _publish();
    UnisonNative.volume().then((volume) {
      _volumes.isUser(volume);
      _volume = volume;
      _publish();
    }, onError: (_) {});
    // 上次启用的音源等界面在前台、常驻就绪后再启动（见 wake）
    _autoStart = _enabled;
  }

  /// 启动 App 时待恢复的音源
  bool _autoStart = false;

  bool get _running => _status?.running ?? false;

  bool get _calibrating => _calibration.stage == CalibrationStage.running;

  /// 跟随音源的设备按此音量换算：临时提高期间为提高前的音量
  double? get _sourceVolume => _boostedFrom ?? _volume;

  Future<void> _setLocalVolume(double volume) {
    _volume = volume;
    return _guard(() async => _volume = await _volumes.set(volume));
  }

  /// 用户调整了本机音量：临时提高期间以调整为准，不再恢复
  void _onUserVolume(double volume) {
    _volume = volume;
    _boostedFrom = null;
    _publish();
  }

  /// 应下发给设备的接收开关、偏移、音箱保活间隔、强制输出与音量；非参与者偏移为 0。校准期间暂停保活并
  /// 强制输出，校准中退出时断开前的最后一次下发按偏好恢复
  ({bool receive, int offset, int keepAwakeIntervalSec, bool forceOutput, double? volume}) _desired(_Peer peer) => (
    receive: peer.receive,
    offset: _plan.offsets[peer.id] ?? 0,
    keepAwakeIntervalSec: (!_calibrating || _exited) ? (peer.keepAwakeEndpoints[_outputEndpoint(peer)] ?? 0) : 0,
    forceOutput: _calibrating && !_exited,
    volume: _boosted[peer.id] ?? peer.volume.target(_sourceVolume),
  );

  /// 设备回报的实际状态与应下发的一致
  bool _synced(_Peer peer) {
    final desired = _desired(peer);
    return peer.reportedReceiving == desired.receive &&
        (!desired.receive ||
            (peer.reportedOffsetUs == desired.offset &&
                peer.reportedKeepAwakeIntervalSec == desired.keepAwakeIntervalSec &&
                peer.reportedForceOutput == desired.forceOutput)) &&
        (desired.volume == null || peer.reportedVolume == desired.volume);
  }

  /// 接收端最新回报的出声端；不像 [_Peer.endpointKey] 那样在输出重建或延迟未知时沿用旧出声端
  String? _outputEndpoint(_Peer peer) {
    final stats = peer.stats;
    if (!peer.receive || stats == null || !stats.running || stats.outputEndpoint.isEmpty) return null;
    return stats.outputEndpoint;
  }

  /// 可微调的出声端：排程所用的出声端与实际回报的一致时才有。换到的出声端延迟未知、排程仍沿用旧出声端
  /// 期间没有，免得改到旧出声端的档案
  String? _trimEndpoint(_Peer peer) {
    final key = peer.endpointKey;
    return key != null && key == _outputEndpoint(peer) ? key : null;
  }

  /// 接收端当前出声端的对齐量：extra − trim − shift
  int _alignUs(_Peer peer) {
    final endpoint = peer.currentEndpoint;
    if (endpoint == null) return 0;
    return endpoint.extraUs - endpoint.trimUs - bandShift(_weight, endpoint.gaps, _localGaps);
  }

  TimingPlan _computePlan() => planTiming(
    networkBufferUs: _networkBufferUs,
    localLatencyUs: _channels[baseChannel(_channels)]?.midUs ?? 0,
    receivers: {
      for (final peer in _peers.values)
        if (peer.receive && peer.connection != null)
          peer.id: (outputLatencyUs: peer.heldLatencyUs, alignUs: _alignUs(peer)),
    },
  );

  void _replan() {
    _plan = _computePlan();
    if (!_running || (_timingFailedAt != 0 && nowUs - _timingFailedAt < _retryUs)) return;
    if (_networkBufferUs != _sentNetworkBufferUs) {
      final us = _networkBufferUs;
      _sentNetworkBufferUs = us;
      _guard(() async {
        try {
          await UnisonNative.setSourceLatencyUs(us);
        } catch (_) {
          if (_sentNetworkBufferUs == us) {
            _sentNetworkBufferUs = null;
            _timingFailedAt = nowUs;
          }
          rethrow;
        }
      });
    }
    if (_plan.localDelayUs != _sentLocalDelayUs) {
      final us = _plan.localDelayUs;
      _sentLocalDelayUs = us;
      _guard(() async {
        try {
          await UnisonNative.setLocalDelayUs(us);
        } catch (_) {
          if (_sentLocalDelayUs == us) {
            _sentLocalDelayUs = null;
            _timingFailedAt = nowUs;
          }
          rethrow;
        }
      });
    }
  }

  /// 统一更新接收端的当前出声端与保持延迟；出声端变化时清空稳定计时，排程冻结期间并记录该设备。
  /// 采用的延迟有变化时记到该出声端并保存
  void _setEndpoint(_Peer peer, String? key, int? latencyUs) {
    if (peer.endpointKey != key) {
      if (_planFrozen) _endpointChanged.add(peer.id);
      peer.resetStability();
    }
    peer
      ..endpointKey = key
      ..heldLatencyUs = latencyUs;
    if (key != null && latencyUs != null && peer.latencyEndpoints[key] != latencyUs) {
      peer.latencyEndpoints[key] = latencyUs;
      _savePeers();
    }
  }

  /// 按回报更新接收端的当前出声端及其保持的系统输出延迟。接收中而出声端为空时沿用上一组出声端与延迟；
  /// 换到的出声端延迟暂时未知（刚开始接收、输出流重建、尚无渲染样本）时改用该出声端上次采用的延迟，
  /// 也没有时沿用上一组，等延迟就绪再切换；排程冻结期间只要上报的出声端与当前不同，即使延迟尚未就绪
  /// 也记为已切换
  void _updateEndpoint(_Peer peer) {
    final stats = peer.stats;
    if (!peer.receive || stats == null || !stats.running) {
      _setEndpoint(peer, null, null);
      return;
    }
    final key = stats.outputEndpoint;
    if (key.isEmpty) return;
    final latency = stats.outputLatencyUs;
    if (peer.endpointKey != key) {
      if (_planFrozen) _endpointChanged.add(peer.id);
      final adopted = latency ?? peer.latencyEndpoints[key];
      if (adopted == null) return;
      _setEndpoint(peer, key, adopted);
    } else if (latency != null) {
      final held = peer.heldLatencyUs;
      if (held == null || (latency - held).abs() > _latencyHoldUs) {
        _setEndpoint(peer, key, latency);
      }
    }
  }

  /// 接收端与本机基准通道对齐
  BandGaps get _localGaps => localGapsOf(_channels);

  /// 已下发给原生的各通道补偿
  Map<String, int>? _sentChannelDelays;

  /// 校准结果或对齐频段变化后，把各通道的补偿下发给运行中的音源
  void _syncChannelDelays() {
    final delays = channelDelays(_channels, _weight);
    if (!_running || mapEquals(delays, _sentChannelDelays)) return;
    _sentChannelDelays = delays;
    _guard(() => UnisonNative.setChannelDelays(delays));
  }

  void _savePeers() {
    _prefs.setString(_peersKey, jsonEncode({for (final peer in _peers.values) peer.id: peer.toJson()}));
  }

  Future<void> _guard(Future<void> Function() action) async {
    try {
      await action();
    } catch (e) {
      _error = e is UnsupportedError ? e.message : '$e';
      _publish();
    }
  }

  /// 正在启动音源
  bool _starting = false;

  /// 已在运行或正在启动时不再重建，避免旧会话的停止被当成关闭
  Future<void> _startSource() async {
    if (_running || _starting) return;
    _starting = true;
    await _guard(() async {
      _error = null;
      _plan = _computePlan();
      final networkBufferUs = _networkBufferUs;
      final localDelayUs = _plan.localDelayUs;
      final delays = channelDelays(_channels, _weight);
      _sentChannelDelays = delays;
      _sentNetworkBufferUs = null;
      _sentLocalDelayUs = null;
      await UnisonNative.startSource(latencyUs: networkBufferUs, localDelayUs: localDelayUs, channelDelays: delays);
      _sentNetworkBufferUs ??= networkBufferUs;
      _sentLocalDelayUs ??= localDelayUs;
    });
    _starting = false;
  }

  // ---- 控制连接 ----

  void _onMessage(Connection connection, Message message) {
    switch (message['t']) {
      case MessageType.hello:
        _onHello(connection, message);
      case MessageType.report:
        if (_links[connection] case final peer?) {
          peer
            ..stats = statsFromJson(message['stats'])
            ..actualVolume = (message['volume'] as num?)?.toDouble()
            // 未知（null）与任何设置都不一致，持续重发直到设备确认
            ..reportedReceiving = message['receiving'] as bool?
            ..reportedOffsetUs = (message['offsetUs'] as num?)?.toInt()
            ..reportedKeepAwakeIntervalSec = (message['keepAwakeIntervalSec'] as num?)?.toInt()
            ..reportedForceOutput = message['forceOutput'] as bool?
            ..reportedVolume = (message['appliedVolume'] as num?)?.toDouble()
            ..blackout = message['blackout'] == true;
          _updateEndpoint(peer);
          if (!_synced(peer)) {
            peer.resetStability();
          } else if (!peer.confirmed) {
            // 确认生效的这次回报所带统计可能仍是生效之前的，从下一次回报开始计
            peer
              ..confirmed = true
              ..stableSince = null;
          } else {
            final stats = peer.stats;
            // 输出停着时没有渲染，误差停在 0，不能算稳定
            final stable =
                stats != null &&
                stats.running &&
                stats.clockReady &&
                stats.outputRendering &&
                stats.syncErrorUs.abs() <= _stableErrorUs;
            peer.stableSince = stable ? (peer.stableSince ?? nowUs) : null;
          }
          _publish();
        }
      case MessageType.localVolume:
        if (_links[connection] case final peer?) {
          if (message['volume'] case final num volume) {
            _boosted.remove(peer.id);
            peer
              ..actualVolume = volume.toDouble()
              ..volume = peer.volume.withVolume(volume.toDouble(), _sourceVolume);
            _savePeers();
            _publish();
          }
        }
      case MessageType.command:
        if (_links.containsKey(connection)) {
          if (message['c'] case final String c) command(c, message);
        }
    }
  }

  void _onHello(Connection connection, Message message) {
    final id = message['id'];
    if (message['version'] != Protocol.version || id is! String || id == selfId) {
      connection
        ..send({'t': MessageType.incompatible, 'version': Protocol.version})
        ..close();
      return;
    }
    final peer = _peers.putIfAbsent(id, () => _Peer(id));
    // 同一设备的旧连接（未及时察觉断开）让位给新连接
    if (peer.connection case final old? when !identical(old, connection)) {
      _links.remove(old);
      old.close();
    }
    _setEndpoint(peer, null, null);
    peer
      ..name = message['name'] as String? ?? peer.name
      ..platform = DevicePlatform.values.asNameMap()[message['platform']] ?? peer.platform
      ..receiverId = (message['receiverId'] as num?)?.toInt()
      ..blackoutSupported = message['blackout'] == true
      ..blackout = false
      ..connection = connection
      ..stats = null
      ..applied = null
      ..reportedReceiving = null
      ..reportedOffsetUs = null
      ..reportedKeepAwakeIntervalSec = null
      ..reportedForceOutput = null
      ..reportedVolume = null
      ..resetStability();
    _links[connection] = peer;
    _savePeers();
    _publish(immediate: true);
  }

  void _onDisconnected(Connection connection) {
    final peer = _links.remove(connection);
    if (peer == null || !identical(peer.connection, connection)) return;
    _boosted.remove(peer.id);
    _setEndpoint(peer, null, null);
    peer
      ..connection = null
      ..stats = null
      ..resetStability();
    _publish();
  }

  // ---- 控制台操作 ----

  @override
  void command(String command, [Map<String, Object?> args = const {}]) {
    final id = args['id'];
    final peer = _peers[id];
    // 校准期间原生侧不接受时序修改，测量也按开始时的设置换算
    if (_calibrating && _timing.contains(command)) {
      _publish();
      return;
    }
    switch (command) {
      case Command.media:
        if (MediaCommand.values.asNameMap()[args['action']] case final action?) {
          _guard(() => UnisonNative.mediaCommand(action));
        }
      case Command.seek:
        if (args['positionUs'] case final num position) {
          _guard(() => UnisonNative.mediaSeek(position.toInt()));
        }
      case Command.source:
        _enabled = args['on'] == true;
        _prefs.setBool(_enabledKey, _enabled);
        if (_enabled) {
          _startSource();
        } else {
          _error = null;
          _guard(UnisonNative.stopSource);
        }
      case Command.networkBuffer:
        if (args['us'] case final num us) {
          _networkBufferUs = max(0, us.toInt());
          _prefs.setInt(_networkBufferKey, _networkBufferUs);
        }
      case Command.trim:
        if (peer != null) {
          if (args['deltaUs'] case final num delta) {
            if (_trimEndpoint(peer) case final key?) {
              final deviceName = peer.stats?.outputDevice ?? '';
              final endpoint = peer.endpoints.putIfAbsent(key, () => _Endpoint(name: deviceName));
              if (deviceName.isNotEmpty) endpoint.name = deviceName;
              endpoint.trimUs += delta.toInt();
              _savePeers();
            }
          }
        }
      case Command.volume:
        if (args['value'] case final num value) {
          final volume = value.toDouble().clamp(0.0, 1.0).toDouble();
          if (id == selfId) {
            _boostedFrom = null;
            _setLocalVolume(volume);
          } else if (peer != null) {
            _boosted.remove(peer.id);
            peer.volume = peer.volume.withVolume(volume, _sourceVolume);
            _savePeers();
          }
        }
      case Command.volumeMode:
        if (VolumeMode.values.asNameMap()[args['mode']] case final mode?) {
          if (peer != null) {
            _boosted.remove(peer.id);
            peer.volume = peer.volume.switchTo(mode, peer.actualVolume, _sourceVolume);
            _savePeers();
          }
        }
      case Command.receive:
        if (peer != null) {
          peer.receive = args['on'] == true;
          if (!peer.receive) _setEndpoint(peer, null, null);
          _savePeers();
        }
      case Command.blackout:
        if (args['on'] case final bool on) peer?.connection?.send({'t': MessageType.blackout, 'on': on});
      case Command.keepSpeakerAwake:
        if (peer != null) {
          if (args case {'endpoint': final String endpoint, 'intervalSec': final int interval} when endpoint.isNotEmpty) {
            if (interval > 0) {
              peer.keepAwakeEndpoints[endpoint] = interval;
            } else {
              peer.keepAwakeEndpoints.remove(endpoint);
            }
            _savePeers();
          }
        }
      case Command.calibrate:
        _calibrate();
      case Command.calibrateCancel:
        if (_calibration.stage == CalibrationStage.running) {
          _cancelled = true;
          _guard(UnisonNative.cancelCalibration);
        }
      case Command.calibrateUndo:
        _undoCalibration();
      case Command.calibrateClose:
        if (_calibration.stage != CalibrationStage.running) {
          _calibration = const CalibrationView();
          _undo = null;
        }
      case Command.boost:
        if (args['on'] case final bool on) {
          _boost = on;
          _prefs.setBool(_boostKey, on);
        }
        if (args['level'] case final num level) {
          _boostLevel = level.toDouble().clamp(0.0, 1.0).toDouble();
          _prefs.setDouble(_boostLevelKey, _boostLevel);
        }
      case Command.bandWeight:
        if (args['weight'] case final num weight) {
          _weight = weight.toDouble().clamp(0.0, 1.0).toDouble();
          _prefs.setDouble(_weightKey, _weight);
          _syncChannelDelays();
        }
    }
    _publish();
  }

  // ---- 校准 ----

  void _failCalibration(String message) {
    _calibration = CalibrationView(stage: CalibrationStage.failed, message: message);
    _publish();
  }

  Future<void> _calibrate() async {
    if (_calibration.stage == CalibrationStage.running) return;
    if (!_running) {
      _failCalibration('音源未启动');
      return;
    }
    final receiving = _status?.receiverIds.toSet() ?? const {};
    final peers = {
      for (final peer in _peers.values)
        if (peer.receiverId case final rid? when peer.connection != null && receiving.contains(rid))
          rid: peer,
    };
    if (peers.isEmpty) {
      _failCalibration('没有正在接收的设备');
      return;
    }
    _cancelled = false;
    _calibration = const CalibrationView(stage: CalibrationStage.running, description: '准备中');
    final undo = (
      channels: _channels,
      peers: {
        for (final peer in _peers.values)
          peer.id: {for (final MapEntry(:key, :value) in peer.endpoints.entries) key: value.copy()},
      },
    );
    _publish(immediate: true);
    try {
      if (_boost) _raiseVolumes(peers.values);
      await _waitStable(peers.values);
      // 同步稳定后冻结排程，测量按此刻的设置换算
      _planFrozen = true;
      _endpointChanged.clear();
      final startNetworkBufferUs = _networkBufferUs;
      final startLocalDelayUs = _plan.localDelayUs;
      final startOffsets = {for (final peer in peers.values) peer.id: _plan.offsets[peer.id] ?? 0};
      final startEndpoints = {
        for (final peer in peers.values) peer.id: (key: peer.endpointKey, name: peer.stats?.outputDevice ?? ''),
      };
      final result = await UnisonNative.calibrate(
        receiverIds: peers.keys.toList(),
        bands: CalibrationBand.values,
        onProgress: (progress) {
          _calibration = CalibrationView(
            stage: CalibrationStage.running,
            step: progress.step,
            totalSteps: progress.totalSteps,
            description: progress.description,
          );
          _publish();
        },
      );
      // 计算期间取消的不应用
      if (_cancelled) throw const CalibrationFailure('已取消');
      final outcome = solveCalibration(
        networkBufferUs: startNetworkBufferUs,
        offsets: startOffsets,
        localDelayUs: startLocalDelayUs,
        local: {for (final channel in result.local) channel.channel: channel.measurements},
        receivers: {
          for (final MapEntry(key: rid, value: peer) in peers.entries)
            peer.id: result.receivers[rid] ?? const [],
        },
      );
      _undo = undo;
      _channels = outcome.channels;
      final switched = <String>{};
      for (final peer in peers.values) {
        final extra = outcome.extraUs[peer.id];
        if (extra == null) continue;
        final start = startEndpoints[peer.id]!;
        final key = start.key;
        if (key == null || _endpointChanged.contains(peer.id)) {
          switched.add(peer.id);
          continue;
        }
        final deviceName = peer.stats?.outputDevice ?? '';
        peer.endpoints[key] = _Endpoint(
          name: deviceName.isNotEmpty ? deviceName : start.name,
          extraUs: extra,
          trimUs: 0,
          gaps: outcome.gaps[peer.id],
        );
      }
      _saveCalibration();
      _replan();
      _syncChannelDelays();
      _calibration = CalibrationView(
        stage: CalibrationStage.done,
        canUndo: true,
        rows: [
          CalibrationRow(name: LocalSettings.deviceName, result: '本机延迟 ${formatMs(_plan.localDelayUs)}'),
          for (final channel in _channelViews())
            CalibrationRow(
              name: '本机 · ${channelName(channel.channel)}',
              result: channel.base
                  ? '出声 ${formatMs(channel.latencyUs)} · 基准'
                  : '出声 ${formatMs(channel.latencyUs)} · 补偿 +${formatMs(channel.compensationUs)}',
              detail: _gapsNote(_channels[channel.channel]!.gaps),
            ),
          for (final channel in outcome.unmeasured)
            CalibrationRow(name: '本机 · ${channelName(channel)}', result: '未测到测试音'),
          for (final peer in peers.values)
            if (outcome.missing.contains(peer.id))
              CalibrationRow(name: peer.name, result: '未测到测试音')
            else if (switched.contains(peer.id))
              CalibrationRow(name: peer.name, result: '输出已切换，未采用')
            else
              CalibrationRow(
                name: peer.name,
                result: '额外延迟 ${formatMs(outcome.extraUs[peer.id]!)}',
                detail: bandNote(outcome.gaps[peer.id]!, _localGaps),
              ),
        ],
      );
      _publish();
    } on CalibrationFailure catch (e) {
      _failCalibration(e.message);
    } catch (e) {
      _failCalibration(_cancelled ? '已取消' : (e is UnsupportedError ? '${e.message}' : '$e'));
    } finally {
      _planFrozen = false;
      _restoreVolumes();
    }
  }

  /// 把本机与参与校准的设备中音量低于设定值的临时提高到该值；各设备是否设好由
  /// [_waitStable] 按回报确认
  void _raiseVolumes(Iterable<_Peer> peers) {
    final level = _boostLevel;
    for (final peer in peers) {
      final actual = peer.actualVolume;
      if (actual == null || actual < level) _boosted[peer.id] = level;
    }
    if (_volume case final local? when local < level) {
      _boostedFrom = local;
      _setLocalVolume(level);
    }
    _publish(immediate: true);
  }

  /// 等各参与设备的设置按回报生效、同步误差持续稳定；断开或超时则以失败结束
  Future<void> _waitStable(Iterable<_Peer> peers) async {
    final deadline = nowUs + _stableTimeoutUs;
    _calibration = const CalibrationView(stage: CalibrationStage.running, description: '等待同步稳定');
    _publish();
    while (true) {
      if (_cancelled) throw const CalibrationFailure('已取消');
      _replan();
      final now = nowUs;
      bool stable(_Peer peer) {
        final since = peer.stableSince;
        return since != null && now - since >= _stableHoldUs && peer.heldLatencyUs != null && _synced(peer);
      }

      final waiting = [for (final peer in peers) if (!stable(peer)) peer];
      if (waiting.isEmpty) return;
      for (final peer in waiting) {
        if (peer.connection == null) throw CalibrationFailure('${peer.name} 已断开');
      }
      if (now >= deadline) {
        throw CalibrationFailure(
          '${waiting.map((p) => p.name).join('、')} 同步未稳定（误差需持续在 ${formatMs(_stableErrorUs)} 内）',
        );
      }
      await Future<void>.delayed(const Duration(milliseconds: 250));
    }
  }

  /// 恢复临时提高的音量；期间调整过的设备已不在其中
  void _restoreVolumes({bool immediate = false}) {
    _boosted.clear();
    if (_boostedFrom case final volume?) {
      _boostedFrom = null;
      _setLocalVolume(volume);
    }
    _publish(immediate: immediate);
  }

  static String _gapsNote(BandGaps gaps) {
    if (gaps.isEmpty) return '未测到低频';
    return [
      for (final MapEntry(key: band, value: gap) in gaps.entries)
        '${bandLabel(band)}${gap < 0 ? '早' : '晚'} ${formatMs(gap.abs())}',
    ].join('，');
  }

  /// 已校准的通道，出声慢的在前
  List<ChannelView> _channelViews() {
    final base = baseChannel(_channels);
    final delays = channelDelays(_channels, _weight);
    return [
      for (final MapEntry(key: channel, value: latency) in _channels.entries)
        ChannelView(channel: channel, latencyUs: latency.midUs, compensationUs: delays[channel]!, base: channel == base),
    ]..sort((a, b) => b.latencyUs.compareTo(a.latencyUs));
  }

  void _saveCalibration() {
    _prefs.setString(_channelsKey, jsonEncode(channelsToJson(_channels)));
    _savePeers();
  }

  void _undoCalibration() {
    final undo = _undo;
    if (undo == null || _calibration.stage == CalibrationStage.running) return;
    _undo = null;
    _channels = undo.channels;
    for (final MapEntry(key: id, value: saved) in undo.peers.entries) {
      if (_peers[id] case final peer?) {
        peer.endpoints = {for (final MapEntry(:key, :value) in saved.entries) key: value.copy()};
      }
    }
    _saveCalibration();
    _replan();
    _syncChannelDelays();
    _calibration = const CalibrationView(message: '已撤销本次校准');
  }

  // ---- 状态 ----

  void _publish({bool immediate = false}) {
    if (immediate) {
      _publishTimer?.cancel();
      _publishTimer = null;
      _doPublish();
      return;
    }
    _publishTimer ??= Timer(const Duration(milliseconds: 50), () {
      _publishTimer = null;
      _doPublish();
    });
  }

  void _doPublish() {
    if (!_planFrozen) _replan();
    final status = _status;
    final receiving = status?.receiverIds.toSet() ?? const {};
    final others = _peers.values.toList()
      ..sort((a, b) {
        if ((a.connection == null) != (b.connection == null)) return a.connection == null ? 1 : -1;
        return a.name.compareTo(b.name);
      });
    BandGaps peerGaps(_Peer peer) => peer.currentEndpoint?.gaps ?? const {};
    final available = _localGaps.isNotEmpty || _peers.values.any((p) => peerGaps(p).isNotEmpty);
    final channels = _channelViews();
    final state = ConsoleState(
      sourceId: selfId,
      source: SourceView(
        running: status?.running ?? false,
        networkBufferUs: _networkBufferUs,
        totalLatencyUs: _plan.totalUs,
        localDelayUs: _plan.localDelayUs,
        error: _error,
        sessions: [
          for (final s in status?.sessions ?? const <CapturedSession>[])
            SessionView(
              app: s.appName ?? s.packageName ?? 'uid ${s.uid}',
              channel: s.channel,
              delayUs: s.delayUs,
              calibrated: _channels.containsKey(s.channel),
            ),
        ],
        uncaptured: [
          for (final s in status?.uncaptured ?? const <UncapturedSession>[])
            UncapturedView(app: s.appName ?? s.packageName ?? 'uid ${s.uid}', packageName: s.packageName, sessionId: s.sessionId),
        ],
        channels: channels,
      ),
      media: _media == null ? null : MediaView.of(_media!),
      devices: [
        DeviceView(
          id: selfId,
          name: LocalSettings.deviceName,
          platform: DevicePlatform.android,
          isSource: true,
          online: true,
          receive: false,
          receiving: false,
          trimUs: null,
          volume: VolumeSetting.initial,
          actualVolume: _volume,
          stats: null,
        ),
        for (final peer in others)
          DeviceView(
            id: peer.id,
            name: peer.name,
            platform: peer.platform,
            isSource: false,
            online: peer.connection != null,
            receive: peer.receive,
            receiving: peer.connection != null && receiving.contains(peer.receiverId),
            trimUs: _trimEndpoint(peer) == null ? null : (peer.currentEndpoint?.trimUs ?? 0),
            volume: peer.volume,
            actualVolume: peer.actualVolume,
            stats: peer.stats,
            blackout: peer.blackoutSupported && peer.connection != null ? peer.blackout : null,
            keepAwakeIntervalSec: switch (_outputEndpoint(peer)) {
              final key? => peer.keepAwakeEndpoints[key] ?? 0,
              null => null,
            },
          ),
      ],
      calibration: _calibration,
      boost: _boost ? _boostLevel : null,
      band: BandView(
        weight: _weight,
        available: available,
        notes: [
          if (available) '本机：${_gapsNote(_localGaps)}',
          for (final peer in others)
            if (peerGaps(peer) case final gaps when gaps.isNotEmpty) '${peer.name}：${bandNote(gaps, _localGaps)}',
        ],
      ),
      sentAtUs: nowUs,
    );
    _state.value = state;
    final message = {'t': MessageType.state, 's': state.toJson()};
    for (final connection in _links.keys) {
      connection.send(message);
    }
    final now = nowUs;
    for (final peer in _links.values) {
      final desired = _desired(peer);
      // boost：音量为校准临时提高的值，设备据此自行保存恢复用的音量
      final apply = jsonEncode({
        'receive': desired.receive,
        'offsetUs': desired.offset,
        'keepAwakeIntervalSec': desired.keepAwakeIntervalSec,
        'forceOutput': desired.forceOutput,
        'volume': desired.volume,
        'boost': _boosted.containsKey(peer.id),
      });
      // 以设备回报的实际状态为准：未生效的定期重发
      if (apply == peer.applied && (_synced(peer) || now - peer.appliedAt < _retryUs)) continue;
      if (apply != peer.applied) peer.resetStability();
      peer
        ..applied = apply
        ..appliedAt = now;
      peer.connection?.send({'t': MessageType.apply, ...jsonDecode(apply) as Map<String, dynamic>});
    }
  }
}
