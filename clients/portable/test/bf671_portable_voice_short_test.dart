import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/audio_record_channel.dart';

/// Generates deterministic 16kHz PCM16LE sine-wave bytes at normalized [rms].
Uint8List _sinePcm16(int durationMs, {required double rms, double freqHz = 440.0}) {
  final int samples = (16000 * durationMs) ~/ 1000;
  final Uint8List out = Uint8List(samples * 2);
  final ByteData bd = ByteData.sublistView(out);
  final double amp = (rms * math.sqrt(2) * 32767.0).clamp(0.0, 32760.0);
  for (int i = 0; i < samples; i += 1) {
    final int s = (math.sin(2.0 * math.pi * freqHz * i / 16000.0) * amp).round();
    bd.setInt16(i * 2, s.clamp(-32768, 32767), Endian.little);
  }
  return out;
}

/// Generates a realistic speech-like syllable envelope (vowel + weak consonant tail)
/// scaled by [gain] to exercise Yiwei 1:1 far-field pickup without synthetic square waves.
Uint8List _speechEnvelopePcm16(int durationMs, {required double gain}) {
  final int samples = (16000 * durationMs) ~/ 1000;
  final Uint8List out = Uint8List(samples * 2);
  final ByteData bd = ByteData.sublistView(out);
  for (int i = 0; i < samples; i += 1) {
    final double t = i / 16000.0;
    // Modulate syllable envelope between 0.25x (weak consonant) and 1.0x (vowel peak) at 4Hz.
    final double env = 0.25 + 0.75 * (0.5 + 0.5 * math.sin(2.0 * math.pi * 4.0 * t));
    final double wave = 0.65 * math.sin(2.0 * math.pi * 220.0 * t) +
        0.35 * math.sin(2.0 * math.pi * 660.0 * t);
    final int sample = (wave * env * gain * 32767.0).round().clamp(-32768, 32767);
    bd.setInt16(i * 2, sample, Endian.little);
  }
  return out;
}

void main() {
  group('BF-679 Track B: 1:1 Yiwei_C Level/VAD & Afar_C CoreAudio iOS Bridge', () {
    test('P1-1: calcYiweiAudioLevel(rms) uses 20*log10(rms) directly (never /32768) & calibrateMeterLevel matches', () {
      expect(VoiceVadDetector.calcYiweiAudioLevel(double.nan), equals(0));
      expect(VoiceVadDetector.calcYiweiAudioLevel(double.infinity), equals(0));
      expect(VoiceVadDetector.calcYiweiAudioLevel(-0.1), equals(0));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.0), equals(0));
      expect(VoiceVadDetector.calcYiweiAudioLevel(1e-9), equals(0));
      // -50 dBFS (0.003162) -> 0; -49.7 dBFS (0.00327) -> 8 (sole Yiwei threshold)
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.00316), equals(0));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.0033), greaterThanOrEqualTo(8));
      // Real Tingting Chinese speech checkpoints from LLD §1.2:
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.0309), equals(80));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.0722), equals(95));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.10), equals(100));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.2063), equals(100));

      expect(AudioRecordChannel.calibrateMeterLevel(0.0), equals(0.0));
      expect(AudioRecordChannel.calibrateMeterLevel(0.0309), closeTo(0.80, 1e-9));
      expect(AudioRecordChannel.calibrateMeterLevel(0.0722), closeTo(0.95, 1e-9));
      expect(AudioRecordChannel.calibrateMeterLevel(0.10), equals(1.0));
      expect(AudioRecordChannel.yiweiLevelThreshold, equals(8));
      expect(AudioRecordChannel.idleSilenceStopMs, equals(120000));
    });

    test('RS-1: 1.5s short command commits at 890ms (not 800ms) with 300ms preroll + 100ms tail', () {
      expect(VoiceVadDetector.pauseShortMs, equals(890));
      expect(VoiceVadDetector.pauseLongMs, equals(760));
      expect(VoiceVadDetector.resolveSilenceCommitMs(1500), equals(890));
      expect(VoiceVadDetector.resolveSilenceCommitMs(2999), equals(890));
      expect(VoiceVadDetector.resolveSilenceCommitMs(3000), equals(760));

      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      // 400ms leading silence -> trimmed to 300ms (9600B) preroll
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(400, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 400);
      expect(vad.prerollBytes, equals(9600));
      expect(vad.hasSpoken, isFalse);

      // 1.5s desktop-gain speech (0.30x)
      vad.ingestPcmFrame(pcmBytes: _speechEnvelopePcm16(1500, gain: 0.15), rms: 0.07, sampleRate: 16000, chunkMs: 1500);
      expect(vad.hasSpoken, isTrue);

      // 800ms silence (< 890ms) -> must NOT cut yet
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(800, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 800);
      expect(segs, isEmpty);

      // +100ms silence (900ms >= 890ms) -> cuts 1 segment (300ms preroll + 1500ms speech + 100ms tail = 1900ms = 60800B)
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(100, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 100);
      expect(segs.length, equals(1));
      expect(segs.first.isFinal, isFalse);
      expect(segs.first.pcmBytes.length, equals(60800));
    });

    test('RS-2: 500ms mid-sentence pause does NOT split; >=3s utterance commits at 760ms', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      // 1.5s first clause + 500ms thinking pause + 2.0s second clause = 3.5s spoken
      vad.ingestPcmFrame(pcmBytes: _speechEnvelopePcm16(1500, gain: 0.12), rms: 0.06, sampleRate: 16000, chunkMs: 1500);
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(500, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 500);
      expect(segs, isEmpty);
      expect(vad.trailingSilenceMs, equals(500));

      // 1:1 Yiwei_C single-frame silence reset: first 20ms voiced frame resets trailingSilenceMs to 0 immediately.
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.010), rms: 0.010, sampleRate: 16000, chunkMs: 20);
      expect(vad.trailingSilenceMs, equals(0));
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.010), rms: 0.010, sampleRate: 16000, chunkMs: 20);
      expect(vad.trailingSilenceMs, equals(0));

      vad.ingestPcmFrame(pcmBytes: _speechEnvelopePcm16(1960, gain: 0.12), rms: 0.06, sampleRate: 16000, chunkMs: 1960);
      expect(vad.voicedMs, greaterThanOrEqualTo(3000));

      // 700ms silence (< 760ms) -> not cut; +60ms (760ms) -> commits whole 2-clause utterance
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(700, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 700);
      expect(segs, isEmpty);
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(60, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 60);
      expect(segs.length, equals(1));
      expect(segs.first.isFinal, isFalse);
    });

    test('RS-3: quiet far-field 0.15x speech (~0.03 peak, weak 0.006 consonants) detected without chopping', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      // Simulate quiet far-field voice oscillating between 0.030 vowel and 0.006 consonant
      for (int i = 0; i < 40; i += 1) {
        final double rms = i.isEven ? 0.030 : 0.006;
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(50, rms: rms, freqHz: i.isEven ? 300 : 1200),
          rms: rms,
          sampleRate: 16000,
          chunkMs: 50,
        );
      }
      expect(vad.hasSpoken, isTrue);
      expect(vad.voicedMs, equals(2000));
      expect(vad.trailingSilenceMs, equals(0));
      expect(segs, isEmpty);
    });

    test('RS-4: 18s continuous speech hard-cuts at 16s with direct 350ms (11200B) tail overlap (0 valley search)', () {
      expect(VoiceVadDetector.maxSegmentDurationMs, equals(16000));
      expect(VoiceVadDetector.maxCutOverlapDurationMs, equals(350));

      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      for (int i = 0; i < 18; i += 1) {
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(1000, rms: 0.08, freqHz: 320 + i * 10),
          rms: 0.08,
          sampleRate: 16000,
          chunkMs: 1000,
        );
      }
      expect(segs.length, equals(1));
      expect(segs.first.pcmBytes.length, equals(512000));
      expect(segs.first.isFinal, isFalse);

      // Final stop emits remaining 2s + 350ms direct overlap = 2350ms (75200B)
      expect(vad.finishOnStop(emitFinal: true), isNull);
      expect(segs.length, equals(2));
      expect(segs[1].isFinal, isTrue);
      expect(segs[1].pcmBytes.length, equals(75200));
      // Direct tail overlap invariant: first 11200B of seg 2 == last 11200B of seg 1!
      final Uint8List seg1Tail = Uint8List.sublistView(segs[0].pcmBytes, 512000 - 11200);
      final Uint8List seg2Head = Uint8List.sublistView(segs[1].pcmBytes, 0, 11200);
      expect(seg2Head, equals(seg1Tail));
    });

    test('RS-5 & RS-6: 150ms short tail commits >=3200B; pure silence closes silently; 120s idle silence auto-stops', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(
        onSegmentReady: segs.add,
        maxSessionDurationMs: 600000,
        idleSilenceStopMs: 120000,
      );

      // RS-6: 1.2s pure silence + stop -> 'silent', 0 segments emitted
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(1200, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 1200);
      expect(vad.utterSpoken, isFalse);
      expect(vad.finishOnStop(emitFinal: true), equals('silent'));
      expect(segs, isEmpty);

      // RS-5: auto-cut then 150ms short word + manual stop -> emits final >= 3200B (100ms)
      vad.reset();
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(1000, rms: 0.08), rms: 0.08, sampleRate: 16000, chunkMs: 1000);
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(900, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 900);
      expect(segs.length, equals(1));
      vad.ingestPcmFrame(pcmBytes: _sinePcm16(150, rms: 0.06), rms: 0.06, sampleRate: 16000, chunkMs: 150);
      expect(vad.finishOnStop(emitFinal: true), isNull);
      expect(segs.length, equals(2));
      expect(segs[1].isFinal, isTrue);
      expect(segs[1].pcmBytes.length, greaterThanOrEqualTo(3200));

      // Continuous idle silence >= 120_000ms triggers idleSilenceStopReached even when maxSessionDurationMs is 600s
      vad.reset();
      bool stopped = false;
      for (int i = 0; i < 120; i += 1) {
        stopped = vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(1000, rms: 0.001),
          rms: 0.001,
          sampleRate: 16000,
          chunkMs: 1000,
        );
      }
      expect(stopped, isTrue);
      expect(vad.idleSilenceStopReached, isTrue);
      expect(vad.idleSilenceMs, equals(120000));
    });

    test('Optional macOS real Chinese speech WAV (say + afconvert) parses cleanly at 1.0x and 0.15x far-field gain', () {
      if (!Platform.isMacOS ||
          !File('/usr/bin/say').existsSync() ||
          !File('/usr/bin/afconvert').existsSync()) {
        return;
      }
      final Directory tmpDir = Directory.systemTemp.createTempSync('bf679_say_');
      try {
        final String aiffPath = '${tmpDir.path}/speech.aiff';
        final String wavPath = '${tmpDir.path}/speech.wav';
        final ProcessResult sayRes = Process.runSync('/usr/bin/say', <String>[
          '-v', 'Tingting', '-o', aiffPath, '帮我查一下今天的日程安排',
        ]);
        if (sayRes.exitCode != 0) return;
        final ProcessResult convRes = Process.runSync('/usr/bin/afconvert', <String>[
          '-f', 'WAVE', '-d', 'LEI16@16000', '-c', '1', aiffPath, wavPath,
        ]);
        if (convRes.exitCode != 0) return;

        final Uint8List wavBytes = File(wavPath).readAsBytesSync();
        expect(wavBytes.length, greaterThan(44 + 3200));
        final Uint8List rawPcm = Uint8List.sublistView(wavBytes, 44);

        for (final double gain in const <double>[1.0, 0.15]) {
          final Uint8List scaled = Uint8List(rawPcm.length);
          final ByteData srcBd = ByteData.sublistView(rawPcm);
          final ByteData dstBd = ByteData.sublistView(scaled);
          for (int i = 0; i + 1 < rawPcm.length; i += 2) {
            final int s = (srcBd.getInt16(i, Endian.little) * gain).round().clamp(-32768, 32767);
            dstBd.setInt16(i, s, Endian.little);
          }
          final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
          final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);
          const int stepBytes = 1600; // 50ms @ 16kHz
          for (int off = 0; off < scaled.length; off += stepBytes) {
            final Uint8List chunk = Uint8List.sublistView(
              scaled,
              off,
              math.min(off + stepBytes, scaled.length),
            );
            vad.ingestPcmFrame(
              pcmBytes: chunk,
              rms: VoiceVadDetector.computePcm16Rms(chunk),
              sampleRate: 16000,
              chunkMs: (chunk.length * 1000) ~/ 32000,
            );
          }
          // Append 1.0s trailing silence -> commits cleanly
          vad.ingestPcmFrame(pcmBytes: _sinePcm16(1000, rms: 0.0), rms: 0.0, sampleRate: 16000, chunkMs: 1000);
          expect(segs, isNotEmpty, reason: 'Real Chinese speech at gain=$gain must emit >=1 segment');
        }
      } finally {
        tmpDir.deleteSync(recursive: true);
      }
    });

    test('BfAudioRecordBridge.swift satisfies 1:1 Afar_C CoreAudio VPIO + iOS 15 RT safety static contract', () {
      final File swiftFile = File('ios/Runner/BfAudioRecordBridge.swift');
      expect(swiftFile.existsSync(), isTrue);
      final String src = swiftFile.readAsStringSync();
      final int lineCount = src.split('\n').length;
      expect(lineCount, lessThanOrEqualTo(550));

      expect(src, contains('kAudioUnitSubType_VoiceProcessingIO'));
      expect(src, contains('kAudioUnitSubType_RemoteIO'));
      expect(src, contains('bfMicZeroOutputCallback'));
      expect(src, contains('.allowBluetoothA2DP'));
      expect(src, contains('OSMemoryBarrier()'));
      expect(src, contains('0.9896365'));
      expect(src, contains('AudioOutputUnitStop'));
      expect(src, contains('drainRingOnMicQueue(flushPartial: true'));
      expect(src, contains('interruptionNotification'));
      expect(src, contains('routeChangeNotification'));
      expect(src, contains('mediaServicesWereResetNotification'));
      // R2 P1-1: AFStreamAudioEngine.m:489,752-757 .categoryChange self-echo guard & interruption sessionActivated reset
      expect(src, contains('isSessionMatchingDesiredOnQueue'));
      expect(src, contains('reason == .categoryChange'));
      expect(src, contains('sessionActivated = false'));
      // BF-736: 1:1 31ed486f/iPad 48kHz 3:1 fast-path, VPIO AGC=0, 20ms (320-sample) instant chunks
      expect(src, contains('chunkSamples16k = 320'));
      expect(src, contains('kAUVoiceIOProperty_VoiceProcessingEnableAGC, kAudioUnitScope_Global, 0, UInt32(0)'));
      expect(src, contains('sum / 3'));

      // Strictly banned legacy / iOS 18-only / narrowband tokens:
      expect(src, isNot(contains('AVAudioEngine')));
      expect(src, isNot(contains('AVAudioConverter')));
      expect(src, isNot(contains('allowBluetoothHFP')));
      expect(src, isNot(contains('.voiceChat')));
      expect(src, isNot(contains('Synchronization')));
      expect(src, isNot(contains('NSLog')));
    });
  });
}
