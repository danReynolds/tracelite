import 'dart:math' as math;

import 'statistics.dart';
import 'trace.dart';

const String benchmarkDiffSchema = 'tracelite.diff.v1';

final class BenchmarkDiffOptions {
  const BenchmarkDiffOptions({
    this.metric = 'elapsed_ns',
    this.thresholdPercent = 5,
    this.maxCvPercent = 15,
    this.alpha = 0.05,
  });

  final String metric;
  final double thresholdPercent;
  final double maxCvPercent;
  final double alpha;

  Map<String, Object?> toJson() => {
        'metric': metric,
        'threshold_percent': thresholdPercent,
        'max_cv_percent': maxCvPercent,
        'alpha': alpha,
      };
}

Map<String, Object?> benchmarkDiffArtifact({
  required Map<String, Object?> baselineArtifact,
  required Map<String, Object?> candidateArtifact,
  required BenchmarkDiffOptions options,
  String? baselinePath,
  String? candidatePath,
}) {
  final baselinePeers = _peersByName(baselineArtifact);
  final candidatePeers = _peersByName(candidateArtifact);
  final names = baselinePeers.keys.where(candidatePeers.containsKey).toList()
    ..sort();

  return {
    'schema': benchmarkDiffSchema,
    'generated_at': DateTime.now().toUtc().toIso8601String(),
    if (baselinePath != null) 'baseline_path': baselinePath,
    if (candidatePath != null) 'candidate_path': candidatePath,
    'policy': options.toJson(),
    'comparisons': [
      for (final name in names)
        _diffComparison(
          name,
          baselinePeers[name]!,
          candidatePeers[name]!,
          options,
        ),
    ],
  };
}

String benchmarkDiffMarkdown(Map<String, Object?> artifact) {
  if (artifact['schema'] != benchmarkDiffSchema) {
    throw const FormatException('not a tracelite diff artifact');
  }
  final policy = artifact['policy']! as Map<String, Object?>;
  final metric = policy['metric']! as String;
  final comparisons =
      (artifact['comparisons']! as List<Object?>).cast<Map<String, Object?>>();

  final buffer = StringBuffer()
    ..writeln('# tracelite diff')
    ..writeln()
    ..writeln('Metric: `$metric`')
    ..writeln('Threshold: ${_trimDouble(policy['threshold_percent']! as num)}%')
    ..writeln('Max CV: ${_trimDouble(policy['max_cv_percent']! as num)}%')
    ..writeln('Alpha: ${_trimDouble(policy['alpha']! as num)}')
    ..writeln()
    ..writeln(
      '| peer | samples | baseline mean | candidate mean | delta | '
      'delta 95% CI | nonparam p | outliers | change | max cv | verdict |',
    )
    ..writeln('|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|');

  for (final comparison in comparisons) {
    final confidenceInterval =
        comparison['confidence_interval']! as Map<String, Object?>;
    final nonParametric = comparison['non_parametric']! as Map<String, Object?>;
    final outliers = comparison['outliers']! as Map<String, Object?>;
    buffer.writeln(
      '| `${comparison['peer']}` | '
      '${comparison['baseline_samples']}/${comparison['candidate_samples']} | '
      '${_formatMetricValue(metric, comparison['baseline_mean']! as num)} | '
      '${_formatMetricValue(metric, comparison['candidate_mean']! as num)} | '
      '${_formatMetricValue(metric, comparison['delta']! as num)} | '
      '${_formatConfidenceInterval(metric, confidenceInterval)} | '
      '${_formatPValue(nonParametric)} | '
      '${outliers['baseline']}/${outliers['candidate']} | '
      '${_trimDouble(comparison['change_percent']! as num)}% | '
      '${_trimDouble(comparison['max_cv_percent']! as num)}% | '
      '${comparison['verdict']} |',
    );
  }
  return buffer.toString();
}

Map<String, Object?> _diffComparison(
  String name,
  Map<String, Object?> baselinePeer,
  Map<String, Object?> candidatePeer,
  BenchmarkDiffOptions options,
) {
  final baselineMetric =
      _metric(baselinePeer['summary']! as Map<String, Object?>, options.metric);
  final candidateMetric = _metric(
    candidatePeer['summary']! as Map<String, Object?>,
    options.metric,
  );
  final baselineSamples = _sampleMetricValues(baselinePeer, options.metric);
  final candidateSamples = _sampleMetricValues(candidatePeer, options.metric);
  final delta = candidateMetric.mean - baselineMetric.mean;
  final change =
      baselineMetric.mean == 0 ? 0.0 : delta / baselineMetric.mean * 100.0;
  final baselineCv = _cvPercent(baselineMetric);
  final candidateCv = _cvPercent(candidateMetric);
  final maxCv = math.max(baselineCv, candidateCv);
  final ci = welchMeanDeltaConfidenceInterval(
    baselineSamples: baselineSamples,
    candidateSamples: candidateSamples,
  );
  final nonParametric = mannWhitneyTwoSided(
    baselineSamples: baselineSamples,
    candidateSamples: candidateSamples,
  );
  final outliers = tukeyOutlierSummary(
    baselineSamples: baselineSamples,
    candidateSamples: candidateSamples,
  );
  final hasSamples =
      baselineSamples.length >= 2 && candidateSamples.length >= 2;
  final statisticallyClear = ci.excludesZero;
  final nonParametricClear = nonParametric.available &&
      nonParametric.pValue <= options.alpha &&
      nonParametric.directionMatches(change);
  final verdict = !hasSamples
      ? 'insufficient_samples'
      : maxCv > options.maxCvPercent
          ? 'too_noisy'
          : change.abs() < options.thresholdPercent
              ? 'neutral'
              : !statisticallyClear || !nonParametricClear
                  ? 'too_noisy'
                  : change < 0
                      ? 'improved'
                      : 'regressed';

  return {
    'peer': name,
    'baseline_samples': baselineSamples.length,
    'candidate_samples': candidateSamples.length,
    'baseline_mean': baselineMetric.mean,
    'candidate_mean': candidateMetric.mean,
    'delta': delta,
    'confidence_interval': ci.toJson(),
    'non_parametric': nonParametric.toJson(),
    'outliers': outliers.toJson(),
    'change_percent': change,
    'max_cv_percent': maxCv,
    'verdict': verdict,
  };
}

Map<String, Map<String, Object?>> _peersByName(Map<String, Object?> artifact) {
  final peers = artifact['peers'];
  if (peers is! List<Object?>) {
    throw const FormatException('artifact has no peers list');
  }
  return {
    for (final peer in peers.cast<Map<String, Object?>>())
      peer['peer']! as String: peer,
  };
}

_IntStats _metric(Map<String, Object?> summary, String metric) {
  final value = summary[metric];
  if (value is! Map<String, Object?>) {
    throw ArgumentError.value(metric, 'metric', 'not present in summary');
  }
  return _IntStats.fromJson(value);
}

List<int> _sampleMetricValues(Map<String, Object?> peer, String metric) {
  final samples = peer['samples'];
  if (samples is! List<Object?>) return const [];
  return [
    for (final sampleObj in samples)
      if (sampleObj is Map<String, Object?> && sampleObj['status'] == 'ok')
        if (_sampleMetricValue(sampleObj, metric) case final value?) value,
  ];
}

int? _sampleMetricValue(Map<String, Object?> sample, String metric) {
  final direct = sample[metric];
  if (direct is int) return direct;

  final diagnostics = sample['diagnostics'];
  if (diagnostics is Map<String, Object?>) {
    final diagnostic = diagnostics[metric];
    if (diagnostic is int) return diagnostic;
  }

  final spanGroups = sample['span_groups'];
  if (spanGroups is List<Object?>) {
    if (metric == 'trace_span_total_ns') {
      var total = 0;
      for (final group in spanGroups) {
        if (group is Map<String, Object?> && group['total_ns'] is int) {
          total += group['total_ns']! as int;
        }
      }
      return total;
    }

    for (final group in spanGroups) {
      if (group is! Map<String, Object?>) continue;
      if (group['span_name'] != 'sqlite3_step') continue;
      return switch (metric) {
        'sqlite3_step_count' => group['count'] as int?,
        'sqlite3_step_total_ns' => group['total_ns'] as int?,
        _ => null,
      };
    }
  }

  return null;
}

double _cvPercent(_IntStats stats) {
  if (stats.mean == 0) return 0;
  return stats.stddev / stats.mean * 100;
}

String _formatMetricValue(String metric, num value) {
  if (metric.endsWith('_ns')) {
    final rounded = value.round();
    if (rounded < 0) return '-${formatDurationNs(-rounded)}';
    return formatDurationNs(rounded);
  }
  return _trimDouble(value);
}

String _formatConfidenceInterval(
  String metric,
  Map<String, Object?> interval,
) {
  if (interval['available'] != true) return '-';
  return '[${_formatMetricValue(metric, interval['lower']! as num)}, '
      '${_formatMetricValue(metric, interval['upper']! as num)}]';
}

String _formatPValue(Map<String, Object?> result) {
  if (result['available'] != true) return '-';
  final prefix = result['exact'] == true ? '' : '~';
  final pValue = result['p_value']! as num;
  if (pValue < 0.001) return '${prefix}<0.001';
  return '$prefix${_trimDouble(pValue)}';
}

String _trimDouble(num value) {
  final asDouble = value.toDouble();
  if (!asDouble.isFinite) return asDouble.toString();
  if (asDouble.abs() >= 100) return asDouble.toStringAsFixed(0);
  if (asDouble.abs() >= 10) return asDouble.toStringAsFixed(1);
  return asDouble.toStringAsFixed(2);
}

final class _IntStats {
  _IntStats._({
    required this.count,
    required this.total,
    required this.min,
    required this.max,
    required this.mean,
    required this.median,
    required this.p90,
    required this.p99,
    required this.stddev,
  });

  factory _IntStats.fromJson(Map<String, Object?> json) {
    return _IntStats._(
      count: json['count']! as int,
      total: json['total']! as int,
      min: json['min']! as int,
      max: json['max']! as int,
      mean: (json['mean']! as num).toDouble(),
      median: json['median']! as int,
      p90: json['p90']! as int,
      p99: json['p99']! as int,
      stddev: (json['stddev']! as num).toDouble(),
    );
  }

  final int count;
  final int total;
  final int min;
  final int max;
  final double mean;
  final int median;
  final int p90;
  final int p99;
  final double stddev;
}
