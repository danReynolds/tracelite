import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;

import 'package:test/test.dart';
import 'package:tracelite/src/statistics.dart';
import 'package:tracelite/tracelite.dart';

void main() {
  test('diff gates clear changes with nonparametric repetition evidence',
      () async {
    final tempDir = await Directory.systemTemp.createTemp(
      'tracelite-diff-statistics-test-',
    );
    addTearDown(() {
      try {
        tempDir.deleteSync(recursive: true);
      } catch (_) {}
    });

    final baselinePath = '${tempDir.path}/baseline.json';
    final candidatePath = '${tempDir.path}/candidate.json';
    File(baselinePath).writeAsStringSync(
      jsonEncode(
        _artifact('sqlite3', [
          1000000,
          1010000,
          1020000,
          1030000,
          1040000,
        ]),
      ),
    );
    File(candidatePath).writeAsStringSync(
      jsonEncode(
        _artifact('sqlite3', [700000, 710000, 720000, 730000, 740000]),
      ),
    );

    final diff = await Process.run(
      Platform.resolvedExecutable,
      [
        'run',
        'bin/tracelite.dart',
        'diff',
        '--baseline=$baselinePath',
        '--candidate=$candidatePath',
        '--threshold-percent=5',
        '--max-cv-percent=1000',
      ],
      workingDirectory: Directory.current.path,
    );

    expect(
      diff.exitCode,
      0,
      reason: 'diff failed.\nstdout:\n${diff.stdout}\n'
          'stderr:\n${diff.stderr}',
    );
    final output = diff.stdout.toString();
    expect(output, contains('nonparam p'));
    expect(output, contains('outliers'));
    expect(_lineFor(output, 'sqlite3'), contains('| improved |'));
  });

  test('diff reports per-side outlier counts', () async {
    final tempDir = await Directory.systemTemp.createTemp(
      'tracelite-diff-outlier-test-',
    );
    addTearDown(() {
      try {
        tempDir.deleteSync(recursive: true);
      } catch (_) {}
    });

    final baselinePath = '${tempDir.path}/baseline.json';
    final candidatePath = '${tempDir.path}/candidate.json';
    File(baselinePath).writeAsStringSync(
      jsonEncode(
        _artifact('sqlite3', [1000000, 1010000, 1020000, 1030000, 5000000]),
      ),
    );
    File(candidatePath).writeAsStringSync(
      jsonEncode(
        _artifact('sqlite3', [
          1000000,
          1010000,
          1020000,
          1030000,
          1040000,
        ]),
      ),
    );

    final diff = await Process.run(
      Platform.resolvedExecutable,
      [
        'run',
        'bin/tracelite.dart',
        'diff',
        '--baseline=$baselinePath',
        '--candidate=$candidatePath',
        '--max-cv-percent=1000',
      ],
      workingDirectory: Directory.current.path,
    );

    expect(
      diff.exitCode,
      0,
      reason: 'diff failed.\nstdout:\n${diff.stdout}\n'
          'stderr:\n${diff.stderr}',
    );
    expect(_lineFor(diff.stdout.toString(), 'sqlite3'), contains('| 1/0 |'));
  });

  test('Mann-Whitney handles large N without int64 combination overflow', () {
    final baseline = List<int>.generate(40, (i) => 1000 + i);
    final candidate = List<int>.generate(40, (i) => 800 + i);
    final result = mannWhitneyTwoSided(
      baselineSamples: baseline,
      candidateSamples: candidate,
    );
    expect(result.available, isTrue);
    expect(result.exact, isFalse);
    expect(result.pValue, lessThan(0.001));
    expect(result.direction, lessThan(0));
  });

  test('Mann-Whitney uses tie-corrected variance and rank-sum direction', () {
    // All-tied samples should yield p = 1 and direction = 0.
    final tied = mannWhitneyTwoSided(
      baselineSamples: const [5, 5, 5, 5, 5],
      candidateSamples: const [5, 5, 5, 5, 5],
    );
    expect(tied.pValue, 1.0);
    expect(tied.direction, 0.0);

    // Discrete counts with ties: tie-corrected variance should detect clear shift.
    final discrete = mannWhitneyTwoSided(
      baselineSamples: const [10, 10, 10, 10, 10, 11],
      candidateSamples: const [8, 8, 8, 8, 8, 9],
    );
    expect(discrete.exact, isFalse);
    expect(discrete.pValue, lessThan(0.01));
    expect(discrete.direction, lessThan(0));

    // Candidate is strictly faster on 5/6 samples, but 1 huge outlier pushes
    // candidate mean ABOVE baseline mean. Rank-sum direction must still be < 0.
    final outlier = mannWhitneyTwoSided(
      baselineSamples: const [100, 101, 102, 103, 104, 105],
      candidateSamples: const [50, 51, 52, 53, 54, 100000],
    );
    expect(outlier.direction, lessThan(0));
  });

  test('tCritical95 interpolates smoothly and diff markdown columns align', () {
    expect(tCritical95(1.9), greaterThan(4.3));
    expect(tCritical95(1.9), lessThan(5.0));
    expect(tCritical95(10000), closeTo(1.96, 0.005));

    final artifact = benchmarkDiffArtifact(
      baselineArtifact: _artifact('sqlite3', [100, 101, 102, 103, 104]),
      candidateArtifact: _artifact('sqlite3', [80, 81, 82, 83, 84]),
      options: const BenchmarkDiffOptions(),
    );
    final md = benchmarkDiffMarkdown(artifact);
    final tableLines =
        md.split('\n').where((line) => line.startsWith('|')).toList();
    expect(tableLines.length, greaterThanOrEqualTo(3));
    final headerPipes = '|'.allMatches(tableLines[0]).length;
    final sepPipes = '|'.allMatches(tableLines[1]).length;
    final rowPipes = '|'.allMatches(tableLines[2]).length;
    expect(sepPipes, headerPipes);
    expect(rowPipes, headerPipes);
  });
}

Map<String, Object?> _artifact(String peer, List<int> elapsedNs) {
  return {
    'schema': 'tracelite.compare.v1',
    'peers': [
      {
        'peer': peer,
        'summary': {
          'elapsed_ns': _stats(elapsedNs),
        },
        'samples': [
          for (var i = 0; i < elapsedNs.length; i++)
            {
              'repetition': i + 1,
              'status': 'ok',
              'elapsed_ns': elapsedNs[i],
            },
        ],
      },
    ],
  };
}

Map<String, Object?> _stats(List<int> values) {
  final sorted = values.toList()..sort();
  final total = sorted.fold<int>(0, (sum, value) => sum + value);
  final mean = total / sorted.length;
  final variance = sorted.fold<double>(
        0,
        (sum, value) => sum + (value - mean) * (value - mean),
      ) /
      sorted.length;
  return {
    'count': sorted.length,
    'total': total,
    'min': sorted.first,
    'max': sorted.last,
    'mean': mean,
    'median': sorted[sorted.length ~/ 2],
    'p90': sorted[(sorted.length * 0.9).ceil().clamp(0, sorted.length - 1)],
    'p99': sorted[(sorted.length * 0.99).ceil().clamp(0, sorted.length - 1)],
    'stddev': math.sqrt(variance),
    'cv': mean == 0 ? 0 : math.sqrt(variance) / mean,
  };
}

String _lineFor(String output, String peer) {
  return output.split('\n').firstWhere(
        (line) => line.startsWith('| `$peer` |'),
        orElse: () => throw StateError('missing table line for $peer'),
      );
}
