import 'package:flutter_test/flutter_test.dart';
import 'package:unison/control/calibration.dart';
import 'package:unison_native/unison_native.dart';

List<BandMeasurement> _m(int? mid, {int? bass}) => [
  BandMeasurement(band: CalibrationBand.midHigh, arrivalUs: mid, spreadUs: 0, rounds: 3),
  BandMeasurement(band: CalibrationBand.bass, arrivalUs: bass, spreadUs: 0, rounds: 3),
];

void main() {
  test('按开始时的网络缓冲、偏移与本机延迟换算各接收端的额外延迟与本机通道延迟', () {
    final outcome = solveCalibration(
      networkBufferUs: 30000,
      offsets: {'a': 120000, 'b': 115000, 'c': 0},
      localDelayUs: 2000,
      local: {'DEEP_BUFFER': _m(150000, bass: 153000), 'PRIMARY|FAST': _m(60000, bass: 64000), 'DIRECT': _m(null)},
      receivers: {'a': _m(155000, bass: 159000), 'b': _m(143000), 'c': _m(null)},
    );
    // a: 155000 − 30000 − 120000 = 5000；b: 143000 − 30000 − 115000 = -2000
    expect(outcome.extraUs, {'a': 5000, 'b': -2000});
    expect(outcome.missing, {'c'});
    expect(outcome.unmeasured, {'DIRECT'});
    expect(outcome.channels['DEEP_BUFFER']!.midUs, 148000);
    expect(outcome.channels['PRIMARY|FAST']!.midUs, 58000);
    expect(localGapsOf(outcome.channels), {CalibrationBand.bass: 3000});
    expect(bandShift(1, outcome.gaps['a']!, localGapsOf(outcome.channels)), -1000);
    // 中高频差 90ms；按低频时主输出低音比基准晚 1ms，少补 1ms
    expect(channelDelays(outcome.channels, 0), {'DEEP_BUFFER': 0, 'PRIMARY|FAST': 90000});
    expect(channelDelays(outcome.channels, 1), {'DEEP_BUFFER': 0, 'PRIMARY|FAST': 89000});
  });

  test('没有共同低频段时只按中高频补偿，补偿不小于 0', () {
    const channels = {
      'DEEP_BUFFER': ChannelLatency(midUs: 100000, gaps: {CalibrationBand.bass: 1000}),
      'PRIMARY|FAST': ChannelLatency(midUs: 40000, gaps: {CalibrationBand.lowMid: 5000}),
      'FAST': ChannelLatency(midUs: 99000, gaps: {CalibrationBand.bass: 50000}),
    };
    expect(baseChannel(channels), 'DEEP_BUFFER');
    expect(channelDelays(channels, 1), {'DEEP_BUFFER': 0, 'PRIMARY|FAST': 60000, 'FAST': 0});
    expect(channelDelays(channels, 0.5), {'DEEP_BUFFER': 0, 'PRIMARY|FAST': 60000, 'FAST': 0});
    expect(channelDelays(channels, 0)['FAST'], 1000);
  });

  test('排程：本机最慢时本机延迟为 0', () {
    final plan = planTiming(
      networkBufferUs: 30000,
      localLatencyUs: 150000,
      receivers: {'a': (outputLatencyUs: 40000, alignUs: 10000)},
    );
    expect(plan.totalUs, 150000);
    expect(plan.localDelayUs, 0);
    expect(plan.offsets, {'a': 110000});
  });

  test('排程：某接收端最慢时推高总延迟与本机延迟', () {
    final plan = planTiming(
      networkBufferUs: 30000,
      localLatencyUs: 148000,
      receivers: {
        'a': (outputLatencyUs: 40000, alignUs: 5000),
        'bt': (outputLatencyUs: 271000, alignUs: 120000),
      },
    );
    expect(plan.totalUs, 421000);
    expect(plan.localDelayUs, 273000);
    expect(plan.offsets, {'a': 386000, 'bt': 271000});
  });

  test('排程：含未知输出延迟的参与者时不推高总延迟，仍按同一公式计算偏移', () {
    final plan = planTiming(
      networkBufferUs: 30000,
      localLatencyUs: 100000,
      receivers: {
        'known': (outputLatencyUs: 80000, alignUs: 20000),
        'unknown': (outputLatencyUs: null, alignUs: 50000),
      },
    );
    expect(plan.totalUs, 130000);
    expect(plan.localDelayUs, 30000);
    expect(plan.offsets, {'known': 80000, 'unknown': 50000});
  });
}
