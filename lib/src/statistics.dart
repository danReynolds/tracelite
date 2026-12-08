import 'dart:math' as math;

const int _exactMannWhitneyCombinationLimit = 1000000;

final class ConfidenceInterval {
  const ConfidenceInterval({
    required this.lower,
    required this.upper,
  }) : available = true;

  const ConfidenceInterval.unavailable()
      : lower = 0,
        upper = 0,
        available = false;

  final double lower;
  final double upper;
  final bool available;

  bool get excludesZero => available && (upper < 0 || lower > 0);

  Map<String, Object?> toJson() => {
        'available': available,
        if (available) ...{
          'lower': lower,
          'upper': upper,
        },
      };
}

final class MannWhitneyResult {
  const MannWhitneyResult({
    required this.pValue,
    required this.direction,
    required this.exact,
  }) : available = true;

  const MannWhitneyResult.unavailable()
      : pValue = 1,
        direction = 0,
        exact = false,
        available = false;

  final double pValue;

  /// Rank-sum shift direction (`meanU - baselineU`): negative when candidate
  /// values tend to be smaller than baseline, positive when candidate values
  /// tend to be larger than baseline.
  final double direction;
  final bool exact;
  final bool available;

  bool directionMatches(double changePercent) {
    if (direction == 0 || changePercent == 0) return false;
    return direction.sign == changePercent.sign;
  }

  Map<String, Object?> toJson() => {
        'available': available,
        if (available) ...{
          'p_value': pValue,
          'direction': direction,
          'exact': exact,
        },
      };
}

final class OutlierSummary {
  const OutlierSummary({
    required this.baseline,
    required this.candidate,
  });

  final int baseline;
  final int candidate;

  Map<String, Object?> toJson() => {
        'baseline': baseline,
        'candidate': candidate,
      };
}

ConfidenceInterval welchMeanDeltaConfidenceInterval({
  required List<int> baselineSamples,
  required List<int> candidateSamples,
}) {
  if (baselineSamples.length < 2 || candidateSamples.length < 2) {
    return const ConfidenceInterval.unavailable();
  }

  final baseline = _DoubleSample.fromInts(baselineSamples);
  final candidate = _DoubleSample.fromInts(candidateSamples);
  final delta = candidate.mean - baseline.mean;
  final baselineTerm = baseline.variance / baseline.count;
  final candidateTerm = candidate.variance / candidate.count;
  final standardError = math.sqrt(baselineTerm + candidateTerm);
  if (standardError == 0) {
    return ConfidenceInterval(lower: delta, upper: delta);
  }

  final numerator = math.pow(baselineTerm + candidateTerm, 2).toDouble();
  final denominator = math.pow(baselineTerm, 2) / (baseline.count - 1) +
      math.pow(candidateTerm, 2) / (candidate.count - 1);
  final degreesOfFreedom = denominator == 0 ? 1.0 : numerator / denominator;
  final margin = tCritical95(degreesOfFreedom) * standardError;
  return ConfidenceInterval(lower: delta - margin, upper: delta + margin);
}

MannWhitneyResult mannWhitneyTwoSided({
  required List<int> baselineSamples,
  required List<int> candidateSamples,
}) {
  if (baselineSamples.length < 3 || candidateSamples.length < 3) {
    return const MannWhitneyResult.unavailable();
  }

  final combined = <_RankedValue>[
    for (final value in baselineSamples) _RankedValue(value, true),
    for (final value in candidateSamples) _RankedValue(value, false),
  ]..sort((a, b) => a.value.compareTo(b.value));

  final tieInfo = _assignAverageRanks(combined);
  final baselineCount = baselineSamples.length;
  final candidateCount = candidateSamples.length;
  final baselineRankSum = combined
      .where((value) => value.isBaseline)
      .fold<double>(0, (sum, value) => sum + value.rank);
  final baselineU = baselineRankSum - baselineCount * (baselineCount + 1) / 2.0;
  final maxU = baselineCount * candidateCount.toDouble();
  final meanU = maxU / 2.0;
  final observedMinU = math.min(baselineU, maxU - baselineU);

  final exactPValue = tieInfo.hasTies
      ? null
      : _exactMannWhitneyTwoSidedPValue(
          totalCount: combined.length,
          baselineCount: baselineCount,
          observedMinU: observedMinU,
        );
  final pValue = exactPValue ??
      _approximateMannWhitneyTwoSidedPValue(
        u: baselineU,
        baselineCount: baselineCount,
        candidateCount: candidateCount,
        tieCubeSum: tieInfo.tieCubeSum,
      );

  // Rank-sum direction: baselineU < meanU means candidate ranks higher
  // (candidate > baseline -> positive direction), immune to single outliers.
  final direction = meanU - baselineU;
  return MannWhitneyResult(
    pValue: pValue.clamp(0.0, 1.0).toDouble(),
    direction: direction,
    exact: exactPValue != null,
  );
}

OutlierSummary tukeyOutlierSummary({
  required List<int> baselineSamples,
  required List<int> candidateSamples,
}) {
  return OutlierSummary(
    baseline: tukeyOutlierCount(baselineSamples),
    candidate: tukeyOutlierCount(candidateSamples),
  );
}

int tukeyOutlierCount(List<int> samples) {
  if (samples.length < 4) return 0;
  final sorted = samples.toList()..sort();
  final q1 = _percentileInterpolated(sorted, 0.25);
  final q3 = _percentileInterpolated(sorted, 0.75);
  final iqr = q3 - q1;
  if (iqr == 0) return 0;
  final low = q1 - 1.5 * iqr;
  final high = q3 + 1.5 * iqr;
  return sorted.where((value) => value < low || value > high).length;
}

/// Two-sided 95% Student's t critical value, smoothly interpolated in 1/df
/// across exact reference knots from df = 1 to infinity (1.959964).
double tCritical95(double degreesOfFreedom) {
  if (degreesOfFreedom <= 1.0) return 12.7062047364;
  if (!degreesOfFreedom.isFinite) return 1.9599639845;

  const knots = <(double, double)>[
    (1.0, 12.7062047364),
    (1.5, 6.205347),
    (2.0, 4.3026527299),
    (2.5, 3.550800),
    (3.0, 3.1824463053),
    (4.0, 2.7764451052),
    (5.0, 2.5705818366),
    (6.0, 2.4469118488),
    (7.0, 2.3646242510),
    (8.0, 2.3060041350),
    (9.0, 2.2621571627),
    (10.0, 2.2281388520),
    (12.0, 2.1788128297),
    (15.0, 2.1314495456),
    (20.0, 2.0859634473),
    (25.0, 2.0595385528),
    (30.0, 2.0422724563),
    (40.0, 2.0210753830),
    (60.0, 2.0002978211),
    (120.0, 1.9799304051),
  ];

  const z95 = 1.9599639845;
  final last = knots.last;
  if (degreesOfFreedom >= last.$1) {
    final t = last.$1 / degreesOfFreedom;
    return z95 + (last.$2 - z95) * t;
  }

  for (var i = 0; i < knots.length - 1; i++) {
    final (dfLo, tLo) = knots[i];
    final (dfHi, tHi) = knots[i + 1];
    if (degreesOfFreedom >= dfLo && degreesOfFreedom <= dfHi) {
      final invLo = 1.0 / dfLo;
      final invHi = 1.0 / dfHi;
      final invCur = 1.0 / degreesOfFreedom;
      final frac = (invLo - invCur) / (invLo - invHi);
      return tLo + (tHi - tLo) * frac;
    }
  }
  return z95;
}

_TieInfo _assignAverageRanks(List<_RankedValue> values) {
  var hasTies = false;
  var tieCubeSum = 0.0;
  var index = 0;
  while (index < values.length) {
    var end = index + 1;
    while (end < values.length && values[end].value == values[index].value) {
      end++;
    }
    final tieLength = end - index;
    if (tieLength > 1) {
      hasTies = true;
      final t = tieLength.toDouble();
      tieCubeSum += t * t * t - t;
    }
    final rank = (index + 1 + end) / 2.0;
    for (var i = index; i < end; i++) {
      values[i].rank = rank;
    }
    index = end;
  }
  return _TieInfo(hasTies: hasTies, tieCubeSum: tieCubeSum);
}

double? _exactMannWhitneyTwoSidedPValue({
  required int totalCount,
  required int baselineCount,
  required double observedMinU,
}) {
  final candidateCount = totalCount - baselineCount;
  if (_combinationsExceedLimit(
    totalCount,
    baselineCount,
    _exactMannWhitneyCombinationLimit,
  )) {
    return null;
  }

  var extreme = 0;
  var combinations = 0;

  void visit(int nextRank, int chosen, int rankSum) {
    if (chosen == baselineCount) {
      combinations++;
      final u = rankSum - baselineCount * (baselineCount + 1) / 2.0;
      final minU = math.min(u, baselineCount * candidateCount - u);
      if (minU <= observedMinU + 1e-9) {
        extreme++;
      }
      return;
    }
    final remainingNeeded = baselineCount - chosen;
    for (var rank = nextRank;
        rank <= totalCount - remainingNeeded + 1;
        rank++) {
      visit(rank + 1, chosen + 1, rankSum + rank);
    }
  }

  visit(1, 0, 0);
  return combinations == 0 ? null : extreme / combinations;
}

/// Overflow-safe check for whether C(n, k) > [limit].
bool _combinationsExceedLimit(int n, int k, int limit) {
  final r = math.min(k, n - k);
  var result = 1.0;
  for (var i = 1; i <= r; i++) {
    result = result * (n - r + i) / i;
    if (result > limit) return true;
  }
  return false;
}

double _approximateMannWhitneyTwoSidedPValue({
  required double u,
  required int baselineCount,
  required int candidateCount,
  required double tieCubeSum,
}) {
  final n = baselineCount + candidateCount;
  final mean = baselineCount * candidateCount / 2.0;
  final tieCorrection = n > 1 ? tieCubeSum / (n * (n - 1)) : 0.0;
  final variance =
      (baselineCount * candidateCount / 12.0) * ((n + 1) - tieCorrection);
  if (variance <= 0) return 1;
  final continuity = u > mean
      ? -0.5
      : u < mean
          ? 0.5
          : 0.0;
  final z = (u - mean + continuity) / math.sqrt(variance);
  final oneTail = math.min(_normalCdf(z), 1.0 - _normalCdf(z));
  return math.min(1.0, oneTail * 2.0);
}

double _normalCdf(double z) {
  final sign = z < 0 ? -1.0 : 1.0;
  final x = z.abs();
  final t = 1.0 / (1.0 + 0.2316419 * x);
  final y = 1.0 -
      0.3989422804014327 *
          math.exp(-x * x / 2.0) *
          t *
          (0.319381530 +
              t *
                  (-0.356563782 +
                      t *
                          (1.781477937 +
                              t * (-1.821255978 + 1.330274429 * t))));
  return sign == 1.0 ? y : 1.0 - y;
}

double _percentileInterpolated(List<int> values, double percentile) {
  if (values.isEmpty) return 0;
  final position = (values.length - 1) * percentile;
  final lower = position.floor();
  final upper = position.ceil();
  if (lower == upper) return values[lower].toDouble();
  final weight = position - lower;
  return values[lower] * (1 - weight) + values[upper] * weight;
}

final class _TieInfo {
  const _TieInfo({required this.hasTies, required this.tieCubeSum});

  final bool hasTies;
  final double tieCubeSum;
}

final class _RankedValue {
  _RankedValue(this.value, this.isBaseline);

  final int value;
  final bool isBaseline;
  double rank = 0;
}

final class _DoubleSample {
  _DoubleSample._({
    required this.count,
    required this.mean,
    required this.variance,
  });

  factory _DoubleSample.fromInts(List<int> values) {
    final count = values.length;
    final mean = values.fold<double>(0, (sum, value) => sum + value) / count;
    final variance = count < 2
        ? 0.0
        : values.fold<double>(
              0,
              (sum, value) => sum + math.pow(value - mean, 2),
            ) /
            (count - 1);
    return _DoubleSample._(
      count: count,
      mean: mean,
      variance: variance,
    );
  }

  final int count;
  final double mean;
  final double variance;
}
