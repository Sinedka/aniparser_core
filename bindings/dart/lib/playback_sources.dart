import 'dart:async';

import 'policy.dart';
import 'core_api.dart';

typedef PlaybackSelection = ({int source, int dub, int episode});

final _excludedPlayer = RegExp(
  r'^(anilibria|aksor)([ ._-]*player)?$',
  caseSensitive: false,
);

bool removedPlayer(Object? name) =>
    name is String && _excludedPlayer.hasMatch(name.trim());

List<RecordData> playbackSources(RecordData anime) {
  final sources = <RecordData>[];
  for (final player in rows(anime['players'] ?? [])) {
    if (removedPlayer(player['name'])) continue;
    final dubbers = <RecordData>[];
    for (final dubber in rows(player['dubbers'] ?? [])) {
      final episodes = rows(dubber['episodes'] ?? [])
          .where((ep) => ep['number'] is String && _hasVideo(ep))
          .toList();
      if (episodes.isNotEmpty) dubbers.add({...dubber, 'episodes': episodes});
    }
    if (dubbers.isNotEmpty) sources.add({...player, 'dubbers': dubbers});
  }
  return sources;
}

bool _hasVideo(RecordData episode) {
  final iframe = episode['iframe_url'] as String?;
  if (iframe != null && Uri.tryParse(iframe)?.host == 'player.aksor.tv')
    return false;
  final qualities = episode['qualities'];
  return qualities == null
      ? iframe?.isNotEmpty == true
      : rows(qualities).any(_hasUrl);
}

bool _hasUrl(RecordData quality) =>
    (quality['url'] as String?)?.isNotEmpty == true;

int playbackIndex(List<RecordData> options, String field, Object? value) {
  return decide<int>('playback', {
    'options': [for (final option in options) option[field]],
    'preferred': value,
  });
}

int defaultPlaybackSource(List<RecordData> sources, Object? preferred) =>
    decide<int>('playback', {
      'options': [for (final item in sources) item['name']],
      'preferred': preferred,
      'source': true,
    });

const downloadPlayer = 'download';

int compareEpisodeNumbers(String a, String b) {
  final n = num.tryParse(a);
  final m = num.tryParse(b);
  if (n == null) return m == null ? a.compareTo(b) : 1;
  return m == null ? -1 : n.compareTo(m);
}

RecordData? downloadedSource(Iterable<RecordData> files) {
  final groups = <(String, String), List<RecordData>>{};
  for (final item in files) {
    final player = item['player'] as String;
    final dubber = item['dubber'] as String;
    final number = item['episode'] as String;
    final path = item['path'] as String;
    groups.putIfAbsent((player, dubber), () => []).add({
      'number': number,
      if (item['skips'] != null) 'skips': item['skips'],
      'qualities': [
        {'quality': item['quality'] ?? 'Локальный файл', 'path': path},
      ],
    });
  }
  if (groups.isEmpty) return null;
  for (final episodes in groups.values) {
    episodes.sort((left, right) {
      final a = left['number'] as String;
      final b = right['number'] as String;
      return compareEpisodeNumbers(a, b);
    });
  }
  return {
    'name': downloadPlayer,
    'dubbers': [
      for (final group in groups.entries)
        {
          'name': '${group.key.$1}, ${group.key.$2}',
          'original_player': group.key.$1,
          'original_dubber': group.key.$2,
          'episodes': group.value,
        },
    ],
  };
}

(String, String) playbackOrigin(RecordData source, RecordData dubber) => (
  (dubber['original_player'] ?? source['name']) as String,
  (dubber['original_dubber'] ?? dubber['name']) as String,
);

PlaybackSelection? downloadedSelection(
  List<RecordData> sources, {
  String? player,
  String? dubber,
  String? episode,
}) {
  final source = sources.indexWhere(
    (source) => source['name'] == downloadPlayer,
  );
  if (source < 0) return null;
  final dubbers = rows(sources[source]['dubbers']);
  for (var dub = 0; dub < dubbers.length; dub++) {
    final option = dubbers[dub];
    if (player != null && option['original_player'] != player ||
        dubber != null && option['original_dubber'] != dubber)
      continue;
    final episodes = rows(option['episodes']);
    final index = episode == null
        ? 0
        : episodes.indexWhere((e) => e['number'] == episode);
    if (index >= 0) return (source: source, dub: dub, episode: index);
  }
  return null;
}

// Preserve the episode even if the preferred voice disappeared with its player.
PlaybackSelection? findEpisode(
  List<RecordData> sources,
  String number,
  int preferredSource,
  Object? voice,
) {
  PlaybackSelection? fallback;
  for (final s in [
    preferredSource,
    for (var i = 0; i < sources.length; i++)
      if (i != preferredSource) i,
  ]) {
    final voices = rows(sources[s]['dubbers']);
    for (var d = 0; d < voices.length; d++) {
      final index = rows(voices[d]['episodes'])
          .indexWhere((ep) => ep['number'] == number);
      if (index < 0) continue;
      final target = (source: s, dub: d, episode: index);
      if (voices[d]['name'] == voice) return target;
      fallback ??= target;
    }
  }
  return fallback;
}

PlaybackSelection? adjacentEpisode(
  List<RecordData> sources,
  PlaybackSelection current,
  int step,
) {
  final active = sources[current.source];
  final voice = rows(active['dubbers'])[current.dub];
  final (player, dubber) = playbackOrigin(active, voice);
  final local = active['name'] == downloadPlayer;
  var list = rows(voice['episodes']);
  var (source: s, dub: d, episode: index) = current;
  final number = list[index]['number'] as String;
  if (local) {
    // The local list can be sparse. Follow the complete source's ordering.
    final online = sources.indexWhere((item) => item['name'] == player);
    if (online >= 0) {
      final voices = rows(sources[online]['dubbers']);
      final match = voices.indexWhere((item) => item['name'] == dubber);
      if (match >= 0) {
        final catalog = rows(voices[match]['episodes']);
        final at = catalog.indexWhere((item) => item['number'] == number);
        if (at >= 0 && at + step >= 0 && at + step < catalog.length) {
          s = online;
          d = match;
          index = at;
          list = catalog;
        }
      }
    }
  }
  final target = index + step;
  if (target < 0 || target >= list.length) return null;
  final next = list[target]['number'] as String;
  if (local && s == current.source) {
    final from = num.tryParse(number);
    final to = num.tryParse(next);
    if (from != null && to != null && (to - from).abs() > 1) return null;
  }
  return downloadedSelection(
        sources,
        player: player,
        dubber: dubber,
        episode: next,
      ) ??
      (source: s, dub: d, episode: target);
}

PlaybackSelection initialPlayback(
  List<RecordData> sources,
  RecordData? saved,
  PlaybackSelection? selection, {
  String? player,
  String? voice,
  String? number,
}) {
  final savedEpisode = saved?['episode'] as String?;
  final local =
      downloadedSelection(
        sources,
        player: player ?? saved?['player'] as String?,
        dubber: voice ?? saved?['dubber'] as String?,
        episode: number ?? savedEpisode,
      ) ??
      (selection == null && savedEpisode != null
          ? downloadedSelection(sources, episode: savedEpisode)
          : null);
  if (local ?? selection case final selected?) {
    return selected;
  } else {
    final source = defaultPlaybackSource(sources, saved?['player']);
    final dub = playbackIndex(
      rows(sources[source]['dubbers']),
      'name',
      saved?['dubber'],
    );
    if (savedEpisode != null && removedPlayer(saved?['player'])) {
      final fallback = findEpisode(
        sources,
        savedEpisode,
        source,
        saved?['dubber'],
      );
      if (fallback != null) return fallback;
    }

    return (source: source, dub: dub, episode: 0);
  }
}

int preferredQuality(List<RecordData> streams, String? quality) {
  return decide<int>('playback', {
    'options': [for (final stream in streams) '${stream['quality']}'],
    'preferred': quality,
  });
}

int autoNextDelay({
  required bool enabled,
  required bool available,
  required bool handled,
}) => decide<int>('autoNext', {
  'enabled': enabled,
  'available': available,
  'handled': handled,
});

Timer trackPlayback(bool Function() playing, Future<void> Function() save) =>
    Timer.periodic(const Duration(seconds: 5), (_) {
      if (playing()) unawaited(save());
    });

({int episode, Duration position}) resumePlaybackPosition(
  List<RecordData> episodes,
  int episode,
  Duration position,
  (String, String, String) streamKey,
  RecordData? saved, {
  required bool resumeSaved,
  required bool explicitSelection,
}) {
  final (originalPlayer, originalDubber, _) = streamKey;
  final sameOrigin =
      saved?['player'] == originalPlayer && saved?['dubber'] == originalDubber;
  if (resumeSaved && (sameOrigin || removedPlayer(saved?['player']))) {
    if (sameOrigin && !explicitSelection) {
      episode = playbackIndex(episodes, 'number', saved?['episode']);
    }
    if (episodes[episode]['number'] == saved?['episode'])
      position = Duration(seconds: saved?['time'] ?? 0);
  }
  return (episode: episode, position: position);
}
