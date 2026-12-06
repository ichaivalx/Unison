import 'package:flutter/material.dart';
import 'package:unison_native/unison_native.dart';

import '../control/calibration.dart';
import '../control/models.dart';
import 'panels.dart';
import 'theme.dart';

/// 收起的诊断信息：音源与各接收端的统计
class Diagnostics extends StatefulWidget {
  const Diagnostics({super.key, required this.state});

  final ConsoleState state;

  @override
  State<Diagnostics> createState() => _DiagnosticsState();
}

class _DiagnosticsState extends State<Diagnostics> {
  bool _open = false;

  static String _stats(ReceiverStats s) => [
    '误差 ${formatMs(s.syncErrorUs)}',
    '缓冲 ${formatMs(s.bufferUs)}',
    '往返 ${formatMs(s.rttUs)}',
    '丢包 ${s.lostPackets}',
    '迟到 ${s.latePackets}',
    '欠载 ${s.xruns}',
    '速率 ${s.speedPpm >= 0 ? '+' : ''}${s.speedPpm.toStringAsFixed(1)} ppm',
    '时钟 ${s.clockReady ? '就绪' : '同步中'}',
    '时间戳 ${s.realTimestamp ? '实测' : '推算'}',
    if (s.outputLatencyUs case final latency?) '输出延迟 ${formatMs(latency)}',
    if (s.outputDevice.isNotEmpty) '输出 ${s.outputDevice}',
  ].join('   ');

  @override
  Widget build(BuildContext context) {
    final state = widget.state;
    final colors = context.colors;
    final mono = context.texts.bodySmall?.copyWith(
      color: colors.onSurfaceVariant,
      fontFeatures: tabular,
      height: 1.6,
    );
    final source = state.source;
    return Panel(
      padding: EdgeInsets.zero,
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: [
          InkWell(
            borderRadius: BorderRadius.circular(Grid.panelRadius),
            onTap: () => setState(() => _open = !_open),
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 16),
              child: Row(
                children: [
                  Text('诊断信息', style: context.texts.titleSmall?.copyWith(color: colors.onSurfaceVariant)),
                  const Spacer(),
                  AnimatedRotation(
                    turns: _open ? 0.5 : 0,
                    duration: const Duration(milliseconds: 200),
                    child: Icon(Icons.expand_more_rounded, color: colors.onSurfaceVariant),
                  ),
                ],
              ),
            ),
          ),
          AnimatedSize(
            duration: const Duration(milliseconds: 200),
            alignment: Alignment.topCenter,
            child: !_open
                ? const SizedBox(width: double.infinity)
                : Padding(
                    padding: const EdgeInsets.fromLTRB(20, 0, 20, 18),
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      spacing: 10,
                      children: [
                        Text(
                          [
                            '音源 ${source.running ? '运行中' : '已停止'}',
                            '网络缓冲 ${formatMs(source.networkBufferUs)}',
                            '总延迟 ${formatMs(source.totalLatencyUs)}',
                            '本机延迟 ${formatMs(source.localDelayUs)}',
                            if (source.sessions.isEmpty && source.uncaptured.isEmpty) '采集 无',
                          ].join('   '),
                          style: mono,
                        ),
                        for (final channel in source.channels)
                          Text(
                            '通道 ${channelName(channel.channel)}   出声 ${formatMs(channel.latencyUs)}   '
                            '${channel.base ? '基准' : '补偿 +${formatMs(channel.compensationUs)}'}',
                            style: mono,
                          ),
                        for (final session in source.sessions)
                          Text(
                            '采集 ${session.app}   ${sessionChannel(session)}   生效延迟 ${formatMs(session.delayUs)}',
                            style: mono?.copyWith(color: session.calibrated ? null : colors.error),
                          ),
                        for (final session in source.uncaptured)
                          Text(
                            '未采集 ${session.app}${session.packageName == null || session.packageName == session.app ? '' : ' (${session.packageName})'}'
                            '   会话 ${session.sessionId}   挂载音效被拒（快速或直通通道）',
                            style: mono?.copyWith(color: colors.error),
                          ),
                        for (final device in state.devices)
                          if (!device.isSource)
                            Text.rich(
                              TextSpan(
                                children: [
                                  TextSpan(
                                    text: '${device.name}\n',
                                    style: TextStyle(color: colors.onSurface, fontWeight: FontWeight.w600),
                                  ),
                                  TextSpan(
                                    text: [
                                      if (device.trimUs case final trim?) '微调 ${formatOffset(trim)}' else '微调 —',
                                      if (device.stats case final stats?) _stats(stats) else '无统计',
                                    ].join('   '),
                                  ),
                                ],
                              ),
                              style: mono,
                            ),
                      ],
                    ),
                  ),
          ),
        ],
      ),
    );
  }
}
