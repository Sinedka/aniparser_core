import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data' show BytesBuilder;

import 'core_api.dart';
import 'policy.dart';
import 'anime_record.dart';
import 'playback_sources.dart';

class EpisodeProgress {
  const EpisodeProgress(
    this.state, {
    this.position,
    this.duration,
    this.bytes,
    this.totalBytes,
    this.exactSize = false,
    this.fromHistory = false,
    this.speed,
    this.downloadedFraction,
    this.networkSpeed,
    this.estimatedSeconds,
    this.error,
    this.quality,
    this.httpStatus,
  });

  EpisodeProgress.fromCore(RecordData data)
    : state = data['state'] as String,
      position = (data['position'] as num?)?.toDouble(),
      duration = (data['duration'] as num?)?.toDouble(),
      exactSize = data['size_exact'] == true,
      fromHistory = false,
      totalBytes = (data['total_bytes'] as num?)?.toDouble(),
      bytes = (data['bytes'] as num?)?.toDouble(),
      speed = (data['speed'] as num?)?.toDouble(),
      downloadedFraction = (data['fraction'] as num?)?.toDouble(),
      networkSpeed = (data['bytes_per_second'] as num?)?.toDouble(),
      estimatedSeconds = (data['seconds_left'] as num?)?.toDouble(),
      quality = data['quality']?.toString(),
      httpStatus = data['status'] as int?,
      error = data['error'] as String?;

  final String state;
  final double? position, duration, bytes, totalBytes, speed;
  final bool exactSize, fromHistory;
  final double? downloadedFraction, networkSpeed, estimatedSeconds;
  final String? quality;
  final String? error;
  final int? httpStatus;

  double? get fraction {
    if (state == 'completed') return 1;
    if (downloadedFraction case final fraction?)
      return fraction.clamp(0, 1).toDouble();
    if (bytes != null && (totalBytes ?? 0) > 0) {
      return (bytes! / totalBytes!).clamp(0, 0.99).toDouble();
    }
    final total = duration;
    return total != null && total > 0 && position != null
        ? (position! / total).clamp(0, 1).toDouble()
        : null;
  }

  double? get bytesPerSecond {
    if (state != 'running') return null;
    return networkSpeed ??
        ((position ?? 0) > 0 && (speed ?? 0) > 0 && bytes != null
            ? bytes! * speed! / position!
            : null);
  }

  double? get sizeEstimate {
    if ((totalBytes ?? 0) > 0) return totalBytes;
    if ((bytes ?? 0) > 0 && (fraction ?? 0) > 0) return bytes! / fraction!;
    if (estimatedSeconds != null && bytesPerSecond != null && bytes != null) {
      return bytes! + estimatedSeconds! * bytesPerSecond!;
    }
    return null;
  }

  double? get secondsLeft {
    if (state != 'running') return null;
    final total = duration;
    if (estimatedSeconds != null && estimatedSeconds! > 0)
      return estimatedSeconds;
    if (sizeEstimate != null && (bytesPerSecond ?? 0) > 0) {
      return sizeEstimate! * (1 - (fraction ?? 0)) / bytesPerSecond!;
    }
    return estimatedSeconds ??
        (total != null && fraction != null && (speed ?? 0) > 0
            ? (1 - fraction!) * total / speed!
            : null);
  }
}

double? queueSecondsLeft(Iterable<EpisodeProgress> episodes) =>
    decide<num?>('queue', {
      'action': 'eta',
      'samples': [
        for (final p in episodes)
          if (const {'running', 'queued', 'next'}.contains(p.state))
            {
              'size': p.sizeEstimate ?? 0,
              'fraction': p.fraction ?? 0,
              'seconds': p.secondsLeft,
              'rate': p.bytesPerSecond ?? 0,
            },
      ],
    })?.toDouble();

class DownloadJob {
  DownloadJob(
    this.anime,
    this.player,
    this.dubber,
    this.episodes, {
    this.sequential = false,
  }) : remaining = episodes.length;

  final RecordData anime;
  final String player, dubber;
  final List<String> episodes;
  final bool sequential;
  File? journal;
  bool controlling = false;
  bool reconnecting = false;
  int get total => progress.where((p) => p.state != 'cancelled').length;

  final sampleClock = Stopwatch();
  int? lead;
  double? get secondsLeft => queueSecondsLeft(progress);
  bool get usesHistory => progress.any((p) => p.fromHistory);

  // Use real files from the same release. A median keeps short specials and
  // double-length episodes from skewing a whole season's estimate.
  void updateProgress(
    List<EpisodeProgress> samples,
    Iterable<RecordData> files,
  ) {
    final sizes = <String?, List<int>>{};
    for (final item in files) {
      if (item['anime_id'] != anime['anime_id'] ||
          item['player'] != player ||
          item['dubber'] != dubber)
        continue;
      final size = item['size'];
      if (size is! int || size <= 0) continue;
      final quality = item['quality']?.toString();
      (sizes[null] ??= []).add(size);
      if (quality != null && quality.isNotEmpty)
        (sizes[quality] ??= []).add(size);
    }
    final typical = <String?, double>{};
    for (final entry in sizes.entries) {
      final values = entry.value..sort();
      typical[entry.key] =
          (values[(values.length - 1) ~/ 2] + values[values.length ~/ 2]) / 2;
    }
    progress = samples.map((p) {
      if (p.exactSize || !const {'queued', 'next', 'running'}.contains(p.state))
        return p;
      if (p.state == 'running' && p.sizeEstimate != null) return p;
      final size = typical[p.quality] ?? typical[null];
      if (size == null || size <= (p.bytes ?? 0)) return p;
      return EpisodeProgress(
        p.state,
        position: p.position,
        duration: p.duration,
        bytes: p.bytes,
        totalBytes: size,
        fromHistory: true,
        speed: p.speed,
        downloadedFraction: p.downloadedFraction,
        networkSpeed: p.networkSpeed,
        estimatedSeconds: p.estimatedSeconds,
        quality: p.quality,
        error: p.error,
        httpStatus: p.httpStatus,
      );
    }).toList();
  }

  double? get speed {
    final rate = progress.fold<double>(
      0,
      (sum, p) => sum + (p.bytesPerSecond ?? 0),
    );
    return rate > 0 ? rate : null;
  }

  int attempts = 0;
  DateTime createdAt = DateTime.now();
  int get completed => progress.where((p) => p.state == 'completed').length;
  bool get paused => state == 'paused';
  bool get actionable => journal != null && !controlling;
  bool get hasPending => active || paused;
  bool get hasError =>
      state == 'failed' || progress.any((p) => p.state == 'failed');
  double get fraction {
    final visible = progress.where((p) => p.state != 'cancelled');
    if (visible.isEmpty) return 0;
    return visible.fold<double>(0, (total, p) => total + (p.fraction ?? 0)) /
        visible.length;
  }

  int remaining;
  String state = 'queued';
  String? error;
  String? localError;
  int? httpStatus;
  late List<EpisodeProgress> progress = List.filled(
    episodes.length,
    const EpisodeProgress('queued'),
  );

  bool get active =>
      state == 'queued' || state == 'running' || state == 'waiting';
}

typedef DownloadSelection = ({
  RecordData anime,
  String player,
  String dubber,
  List<String> episodes,
});

abstract class DownloadManager {
  Future<String?> downloadIndex();
  Future<void> startDownloads(bool foreground);
  Future<RecordData?> storageInfo();
  String failureMessage(Object? cause, String fallback);
  void notifyListeners();

  DownloadManager(this.core, {required this.background});

  void initialize() {
    if (this.background) {
      unawaited(ready);
      unawaited(refreshStorage());
    }
  }

  final bool background;
  static int _serial = 0;

  final CoreCall core;
  final jobs = <DownloadJob>[];
  int? availableBytes, totalBytes;
  String? appVersion;
  int? sdk;
  bool deleting = false;
  final _watching = <DownloadJob>{};

  Future<void> refreshStorage() async {
    if (!background || disposed) return;
    try {
      final info = await storageInfo();
      if (info == null || disposed) return;
      availableBytes = info['free'] as int?;
      totalBytes = info['total'] as int?;
      appVersion = info['version'] as String?;
      sdk = info['sdk'] as int?;
      notifyListeners();
    } on Exception {
      // File sizes remain available when Android cannot report capacity.
    }
  }

  bool inQueue(RecordData item) => jobs.any(
    (job) =>
        job.anime['anime_id'] == item['anime_id'] &&
        job.player == item['player'] &&
        job.dubber == item['dubber'] &&
        job.episodes.contains(item['episode']),
  );

  Future<void> markWatched(
    int animeId,
    String player,
    String dubber,
    String number,
  ) async {
    await ready;
    if (disposed) return;
    for (final item in forAnime(animeId)) {
      if (item['player'] != player ||
          item['dubber'] != dubber ||
          item['episode'] != number ||
          item['watched'] == true)
        continue;
      return setWatched([item], true);
    }
  }

  Future<void> setWatched(Iterable<RecordData> items, bool watched) async {
    if (disposed || deleting) return;
    for (final item in items) {
      if (!identical(saved[item['path']], item)) continue;
      item['watched'] = watched;
      item['watched_pending'] = true;
    }
    notifyListeners();
    await _persist();
    await _syncWatched();
  }

  Future<void> _watchWrites = Future.value();

  // Keep the local change until Core acknowledges it. Replaying a batch is
  // idempotent, including after process death or a lost IPC response.
  Future<void> _syncWatched() => _watchWrites = _watchWrites.then((_) async {
    if (disposed || !background) return;
    final batches = <(int, bool), List<String>>{};
    for (final item in saved.values) {
      if (item['watched_pending'] != true) continue;
      final key = (item['anime_id'] as int, item['watched'] == true);
      (batches[key] ??= []).add(item['path'] as String);
    }
    var changed = false;
    for (final entry in batches.entries) {
      final (id, watched) = entry.key;
      for (var start = 0; start < entry.value.length; start += 1000) {
        final paths = entry.value.skip(start).take(1000).toList();
        try {
          await core('setDownloadWatched', {
            'id': id,
            'paths': paths,
            'watched': watched,
          });
        } catch (_) {
          // The device index remains usable while the service is offline.
          continue;
        }
        for (final path in paths) {
          final item = saved[path];
          if (item != null && item['watched'] == watched) {
            item.remove('watched_pending');
            item['watched_migrated'] = true;
            changed = true;
          }
        }
      }
    }
    if (changed) await _persist();
  });

  Future<int> deleteFiles(List<RecordData> items) async {
    if (deleting || disposed) return 0;
    deleting = true;
    notifyListeners();
    var removed = 0;
    try {
      for (final item in items) {
        final path = item['path'] as String;
        if (!identical(saved[path], item) || inQueue(item)) continue;
        await core('removeDownload', {'id': item['anime_id'], 'path': path});
        saved.remove(path);
        removed++;
        if (!saved.values.any((row) => row['anime_id'] == item['anime_id'])) {
          final poster = _posters.remove(item['anime_id']);
          if (poster != null) {
            try {
              await File(poster).delete();
            } on FileSystemException {
              // Deleting the sidecar cover is best effort.
            }
          }
        }
      }
      return removed;
    } finally {
      if (removed > 0) await _persist();
      deleting = false;
      if (!disposed) notifyListeners();
      unawaited(refreshStorage());
    }
  }

  final saved = <String, RecordData>{};
  bool disposed = false;
  String? storageError;
  String? _writeError;
  bool get canRetrySave => _indexDirty && _index != null;
  bool _indexDirty = false;
  File? _index;
  final _posters = <int, String>{};
  final _posterRequests = <int>{};
  Future<void> _writes = Future.value();
  late final Future<void> ready = _restore();

  Future<void> _restore() async {
    try {
      final path = await downloadIndex();
      if (path == null) return;
      final index = _index = File(path);
      if (await index.exists()) {
        try {
          final data = jsonDecode(await index.readAsString());
          if (data is! List) throw const FormatException();
          for (final item in data) {
            if (item is! RecordData ||
                item['path'] is! String ||
                item['anime_id'] is! int) {
              storageError = 'Часть записей о скачанных сериях повреждена.';
              continue;
            }
            final file = item['path'] as String;
            final stat = await File(file).stat();
            if (stat.type == FileSystemEntityType.file) {
              item['size'] = stat.size;
              saved[file] = item;
            }
          }
        } on FormatException {
          // Keep the original data for recovery and import intact service receipts.
          await index.rename(
            '${index.path}.${DateTime.now().microsecondsSinceEpoch}.bak',
          );
          storageError =
              'Список загрузок повреждён. Сохранена резервная копия.';
        }
      }
      if (background) {
        try {
          await _restoreJobs(index);
          await _recoverDownloads(index);
          await _syncWatched();
        } catch (error) {
          storageError = failureMessage(
            error,
            'Не удалось прочитать очередь загрузок.',
          );
        }
      }
      for (final id
          in saved.values
              .map((item) => item['anime_id'])
              .whereType<int>()
              .toSet()) {
        final poster = _posterFile(index, id);
        if (await poster.exists()) _posters[id] = poster.path;
      }
    } catch (error) {
      storageError = failureMessage(
        error,
        'Не удалось прочитать список загрузок.',
      );
      _index = null;
    } finally {
      if (!disposed) notifyListeners();
    }
  }

  Future<void> _recoverDownloads(File index) async {
    // Core records are independent of the UI index and survive its corruption.
    if (!await index.parent.list().any(
      (entry) =>
          entry.path.contains('/offline-anime-') &&
          entry.path.endsWith('.json'),
    ))
      return;
    try {
      final records = rows(
        await core('listDownloads', {}).timeout(const Duration(seconds: 10)),
      );
      var changed = false;
      for (final item in records) {
        final path = item['path'] as String;
        final existing = saved[path];
        if (existing != null &&
            item['watched'] is bool &&
            existing['watched_pending'] != true) {
          changed = changed || existing['watched'] != item['watched'];
          if (existing['watched'] == true &&
              item['watched'] == false &&
              existing['watched_migrated'] != true) {
            existing['watched_pending'] = true;
          } else {
            existing['watched'] = item['watched'];
          }
          changed = changed || existing['watched_migrated'] != true;
          existing['watched_migrated'] = true;
        }
        if (existing != null &&
            existing['episode'] is String &&
            existing['player'] is String &&
            existing['dubber'] is String)
          continue;
        final stat = await File(path).stat();
        if (stat.type != FileSystemEntityType.file) continue;
        saved[path] = {
          ...?existing,
          ...item,
          if (existing?['watched_pending'] == true)
            'watched': existing?['watched'],
          if (item['watched'] is bool) 'watched_migrated': true,
          'size': stat.size,
        };
        changed = true;
      }
      if (changed) await _persist();
    } catch (error) {
      storageError ??= failureMessage(
        error,
        'Не удалось сверить загрузки с ядром.',
      );
    }
  }

  Directory _journalDirectory(File index) =>
      Directory('${index.parent.path}/download-queue');

  Future<void> _restoreJobs(File index) async {
    final directory = _journalDirectory(index);
    if (!await directory.exists()) return;
    final entries = await directory
        .list()
        .where((entry) => entry is File && entry.path.endsWith('.json'))
        .cast<File>()
        .toList();
    entries.sort((a, b) => a.path.compareTo(b.path));
    for (final entry in entries) {
      try {
        final data = await _readJournal(entry);
        final job =
            DownloadJob(
                data['anime'] as RecordData,
                data['player'] as String,
                data['dubber'] as String,
                (data['episodes'] as List).cast<String>(),
                sequential: data['sequential'] == true,
              )
              ..journal = entry
              ..state = data['state'] as String;
        if (job.episodes.isEmpty ||
            job.anime['anime_id'] is! int ||
            job.player.isEmpty ||
            job.dubber.isEmpty ||
            !job.episodes.every((number) => number.isNotEmpty)) {
          throw const FormatException('Invalid download request');
        }
        if (removedPlayer(job.player) &&
            !{'completed', 'cancelled'}.contains(job.state)) {
          // Let the service clear partial files and preserve completed episodes.
          data['state'] = 'queued';
        }
        jobs.add(job);
        try {
          await _update(job, data);
        } catch (_) {
          jobs.remove(job);
          rethrow;
        }
      } catch (error) {
        storageError = failureMessage(
          error,
          'Не удалось восстановить загрузку.',
        );
      }
    }
    if (disposed || !jobs.any((job) => job.active)) return;
    try {
      await startDownloads(false).timeout(const Duration(seconds: 10));
      for (final job in jobs.where((job) => job.active)) {
        unawaited(_track(null, job));
      }
    } catch (error) {
      for (final job in jobs.where((job) => job.active)) {
        job.state = 'failed';
        job.localError = failureMessage(
          error,
          'Не удалось запустить сервис загрузок.',
        );
      }
    }
  }

  File _posterFile(File index, int id) =>
      File('${index.parent.path}/download-posters/$id.img');

  String? posterPath(int id) => _posters[id];

  // Legacy entries may only contain a poster reference and a file path.
  Iterable<RecordData> get playable => saved.values.where(
    (item) =>
        item['player'] is String &&
        item['dubber'] is String &&
        item['episode'] is String,
  );

  Iterable<RecordData> forAnime(int id) =>
      playable.where((item) => item['anime_id'] == id);

  Future<void> cachePoster(RecordData anime, {bool lookup = false}) async {
    final id = anime['anime_id'];
    if (id is! int || id <= 0 || !_posterRequests.add(id)) return;
    try {
      await ready;
      final index = _index;
      if (disposed ||
          index == null ||
          _posters.containsKey(id) ||
          !saved.values.any((item) => item['anime_id'] == id))
        return;
      var urls = posterUrls(anime).toSet();
      if (urls.isEmpty && lookup) {
        final details = await core('details', {
          'id': id,
        }).timeout(const Duration(seconds: 15));
        if (details is RecordData) urls = posterUrls(details).toSet();
      }
      if (urls.isEmpty || disposed) return;
      final file = _posterFile(index, id);
      final client = HttpClient()
        ..connectionTimeout = const Duration(seconds: 5);
      try {
        const limit = 8 * 1024 * 1024;
        const timeout = Duration(seconds: 8);
        for (final url in urls) {
          try {
            final request = await client.getUrl(url).timeout(timeout);
            final response = await request.close().timeout(timeout);
            if (response.statusCode != HttpStatus.ok ||
                response.contentLength > limit)
              continue;
            final bytes = BytesBuilder(copy: false);
            await for (final chunk in response.timeout(timeout)) {
              if (bytes.length + chunk.length > limit)
                throw const FormatException('Poster exceeds the size limit');
              bytes.add(chunk);
            }
            if (bytes.isEmpty || disposed) continue;
            await file.parent.create(recursive: true);
            final temporary = await File('${file.path}.tmp')
                .writeAsBytes(bytes.takeBytes(), flush: true);
            await temporary.rename(file.path);
            _posters[id] = file.path;
            if (!disposed) notifyListeners();
            break;
          } on Exception {
            if (disposed) break;
          }
        }
      } finally {
        client.close(force: true);
      }
    } catch (_) {
      // The cover can be fetched on the next visit when the network returns.
    } finally {
      _posterRequests.remove(id);
    }
  }

  Future<void> _submissions = Future.value();

  Map<String, String> episodeStatuses(DownloadSelection selection) {
    final id = selection.anime['anime_id'] as int;
    return {
      for (final job in jobs)
        if (job.anime['anime_id'] == id &&
            job.player == selection.player &&
            job.dubber == selection.dubber)
          for (var i = 0; i < job.episodes.length; i++)
            if (job.hasPending &&
                !{'failed', 'cancelled'}.contains(job.progress[i].state))
              job.episodes[i]: job.progress[i].state == 'paused'
                  ? 'На паузе'
                  : 'В очереди',
      for (final file in forAnime(id))
        if (file['player'] == selection.player &&
            file['dubber'] == selection.dubber)
          file['episode'] as String: 'Скачана',
    };
  }

  List<List<String>> downloadBatches(
    DownloadSelection selection,
    Set<String> selected, {
    required bool sequential,
  }) {
    const limit = 1000;
    final statuses = episodeStatuses(selection);
    final episodes = selection.episodes
        .where((n) => selected.contains(n) && !statuses.containsKey(n))
        .toSet()
        .toList();
    if (sequential) episodes.sort(compareEpisodeNumbers);
    return [
      for (var i = 0; i < episodes.length; i += limit)
        episodes.skip(i).take(limit).toList(),
    ];
  }

  Future<void> enqueue(
    RecordData anime,
    String player,
    String dubber,
    List<String> episodes, {
    DownloadJob? replacing,
    bool sequential = false,
  }) {
    final submission = _submissions.then(
      (_) => _enqueue(
        anime,
        player,
        dubber,
        episodes,
        replacing: replacing,
        sequential: sequential,
      ),
    );
    _submissions = submission.catchError((Object _) {});
    return submission;
  }

  Future<void> _enqueue(
    RecordData anime,
    String player,
    String dubber,
    List<String> episodes, {
    DownloadJob? replacing,
    bool sequential = false,
  }) async {
    await ready;
    if (disposed) return;
    if (removedPlayer(player)) throw StateError('Removed player');
    if (deleting) throw StateError('File removal in progress');
    if (replacing != null) {
      if (replacing.active || !jobs.contains(replacing)) return;
      episodes = [
        for (var i = 0; i < replacing.episodes.length; i++)
          if (!const {
            'completed',
            'cancelled',
          }.contains(replacing.progress[i].state))
            replacing.episodes[i],
      ];
    }
    if (anime['anime_id'] is! int ||
        player.trim().isEmpty ||
        dubber.trim().isEmpty ||
        episodes.isEmpty ||
        episodes.any((episode) => episode.trim().isEmpty)) {
      throw const FormatException('Invalid episode list');
    }
    final busy = <String>{};
    for (final other in jobs) {
      if (other == replacing ||
          !other.hasPending ||
          other.anime['anime_id'] != anime['anime_id'] ||
          other.player != player ||
          other.dubber != dubber)
        continue;
      for (var i = 0; i < other.episodes.length; i++) {
        if (!{
          'cancelled',
          'failed',
          'completed',
        }.contains(other.progress[i].state))
          busy.add(other.episodes[i]);
      }
    }
    episodes = episodes.toSet().difference(busy).toList();
    if (episodes.isEmpty) return;
    sequential = replacing?.sequential ?? sequential;
    final chapterData = <String, dynamic>{
      if (anime['episode_skips'] case final Map<String, dynamic> savedSkips)
        ...savedSkips,
    };
    final frames = <String, String>{};
    for (final source in playbackSources(anime)) {
      if (source['name'] != player) continue;
      for (final voice in rows(source['dubbers'])) {
        if (voice['name'] != dubber) continue;
        for (final item in rows(voice['episodes'])) {
          if (item['skips'] is Map && episodes.contains(item['number']))
            chapterData[item['number'] as String] = item['skips'];
          if (item['iframe_url'] case final String iframe) {
            frames[item['number'] as String] = iframe;
          }
        }
      }
    }
    final job = DownloadJob(
      chapterData.isEmpty ? anime : {...anime, 'episode_skips': chapterData},
      player,
      dubber,
      episodes,
      sequential: sequential,
    );
    int? id;
    if (background) {
      final index = _index;
      if (index == null) {
        throw StateError('Нет доступа к очереди');
      }
      final directory = await _journalDirectory(index).create(recursive: true);
      final name = 'job-${DateTime.now().microsecondsSinceEpoch}-${_serial++}';
      final temporary = File('${directory.path}/$name.tmp');
      final file = File('${directory.path}/$name.json');
      try {
        await temporary.writeAsString(
          jsonEncode({
            'anime': {
              if (chapterData.isNotEmpty) 'episode_skips': chapterData,
              for (final key in ['anime_id', 'title', 'poster'])
                if (anime[key] != null) key: anime[key],
            },
            'player': player,
            'dubber': dubber,
            'episodes': episodes,
            'sequential': sequential,
            'size_version': 2,
            if (frames.isNotEmpty)
              'iframes': [for (final n in episodes) frames[n] ?? ''],
            'created_at': DateTime.now().millisecondsSinceEpoch,
            'state': 'queued',
            'files': List.filled(episodes.length, null),
          }),
          flush: true,
        );
        await temporary.rename(file.path);
      } on FileSystemException {
        if (await temporary.exists()) await temporary.delete();
        rethrow;
      }
      job.journal = file;
      try {
        await startDownloads(true);
      } catch (_) {
        await _removeJournal(job);
        rethrow;
      }
      if (replacing != null) await _removeJournal(replacing);
    } else {
      id = await core('downloadVideos', {
        'id': anime['anime_id'],
        'player': player,
        'dubber': dubber,
        'episodes': episodes,
        if (sequential) 'sequential': true,
      }) as int;
    }
    if (disposed) return;
    jobs.remove(replacing);
    jobs.add(job);
    notifyListeners();
    unawaited(_track(id, job));
  }

  Future<RecordData> _readJournal(File journal) async {
    final data = jsonDecode(await journal.readAsString()) as RecordData;
    // A small sidecar also works when there is no space to replace the journal.
    if (await File('${journal.path}.interrupted').exists() &&
        !{'completed', 'cancelled', 'paused'}.contains(data['state'])) {
      data['state'] = 'failed';
      data['error'] = 'Download service interrupted';
    }
    if (const {'completed', 'cancelled', 'failed'}.contains(data['state'])) {
      final paths = data['files'] as List;
      for (var i = 0; i < paths.length; i++) {
        final path = paths[i];
        if (path is! String || await File(path).exists()) continue;
        paths[i] = null;
        data['state'] = 'failed';
        data['error'] = 'File not found';
        data.remove('status');
        data.remove('remaining');
        data.remove('episode_progress');
      }
    }
    if (await File('${journal.path}.command').exists() &&
        data['state'] != 'completed') {
      data['state'] = 'queued';
    }
    return data;
  }

  Future<void> control(
    DownloadJob job,
    String action, {
    int? index,
    Set<int>? indices,
  }) async {
    final file = job.journal;
    if (file == null || !jobs.contains(job) || job.controlling || disposed)
      return;
    if (!const {'pause', 'resume', 'cancel', 'next'}.contains(action) ||
        index != null && (index < 0 || index >= job.episodes.length) ||
        indices != null &&
            (index != null ||
                indices.isEmpty ||
                indices.any((i) => i < 0 || i >= job.episodes.length))) {
      throw ArgumentError('Invalid queue command');
    }
    job.controlling = true;
    notifyListeners();
    final command = File('${file.path}.command');
    try {
      if (await command.exists()) throw StateError('Command pending');
      final next = File('${command.path}.tmp');
      await next.writeAsString(
        jsonEncode({
          'action': action,
          if (index != null) 'index': index,
          if (indices != null) 'indices': indices.toList(),
          'order': DateTime.now().microsecondsSinceEpoch,
        }),
        flush: true,
      );
      await next.rename(command.path);
      try {
        await startDownloads(false);
      } catch (_) {
        if (await command.exists()) await command.delete();
        rethrow;
      }
      final deadline = DateTime.now().add(const Duration(seconds: 12));
      while (await command.exists() && jobs.contains(job) && !disposed) {
        if (DateTime.now().isAfter(deadline))
          throw TimeoutException('Queue control');
        await Future<void>.delayed(const Duration(milliseconds: 150));
      }
      if (jobs.contains(job) && !disposed && !_watching.contains(job)) {
        await _update(job, await _readJournal(file));
        if (job.active) unawaited(_track(null, job));
      }
    } finally {
      job.controlling = false;
      if (!disposed) notifyListeners();
    }
  }

  Future<RecordData> _status(int? id, DownloadJob job) async {
    if (id != null) {
      return await core('getDownloadStatus', {
        'job_id': id,
      }).timeout(const Duration(seconds: 10)) as RecordData;
    }
    final data = await _readJournal(job.journal!);
    final ids = data['live_ids'] as RecordData?;
    if (data['state'] == 'running' && ids != null) {
      final progress = _journalProgress(data, job);
      await Future.wait(
        ids.entries.map((entry) async {
          try {
            final live = await core('getDownloadStatus', {
              'job_id': entry.value,
            }).timeout(const Duration(seconds: 3)) as RecordData;
            final metric = rows(live['episode_progress']).single;
            final i = int.parse(entry.key);
            if (metric['state'] == 'running' &&
                progress[i]['state'] == 'running') {
              final sample = {...progress[i], ...metric};
              final previous = job.progress[i];
              final delta = job.sampleClock.elapsedMilliseconds;
              if (sample['bytes_per_second'] == null &&
                  previous.state == 'running' &&
                  previous.bytes != null &&
                  sample['bytes'] is num &&
                  delta > 0) {
                final gained = (sample['bytes'] as num) - previous.bytes!;
                if (gained > 0)
                  sample['bytes_per_second'] = gained * 1000 / delta;
              }
              progress[i] = sample;
            }
          } catch (_) {
            // The service owns publication, even while the UI reconnects.
          }
        }),
      );
      data['episode_progress'] = progress;
    }
    return data;
  }

  List<RecordData> _journalProgress(RecordData data, DownloadJob job) {
    final errors = data['episode_errors'] as RecordData?;
    final files = data['files'] as List;
    final result = <RecordData>[];
    for (var i = 0; i < job.episodes.length; i++) {
      final key = '$i';
      bool marked(String field) =>
          (data[field] as RecordData?)?.containsKey(key) == true;
      final state = files[i] != null
          ? 'completed'
          : marked('cancelled')
          ? 'cancelled'
          : marked('paused')
          ? 'paused'
          : marked('episode_errors') || data['state'] == 'failed'
          ? 'failed'
          : marked('live_ids')
          ? 'running'
          : marked('priority')
          ? 'next'
          : 'queued';
      result.add({
        for (final field in [
          'quality',
          'bytes',
          'fraction',
          if (data['size_version'] == 2) 'total_bytes',
          'size_exact',
          'position',
          'duration',
        ])
          if (data['details']?[key]?[field] case final value?) field: value,
        if (state == 'failed' && errors?[key] is RecordData)
          ...errors![key] as RecordData,
        'state': state,
      });
    }
    return result;
  }

  Future<void> _track(int? id, DownloadJob job) async {
    if (!_watching.add(job)) return;
    try {
      await _poll(id, job);
    } finally {
      _watching.remove(job);
    }
  }

  Future<void> _poll(int? id, DownloadJob job) async {
    var failedChecks = 0;
    while (!disposed) {
      try {
        final status = await _status(id, job);
        if (disposed || !jobs.contains(job)) return;
        await _update(job, status);
        if (disposed) return;
        failedChecks = 0;
      } catch (error) {
        if (disposed || !jobs.contains(job)) return;
        if (error is FormatException ||
            error is TypeError ||
            error is FileSystemException ||
            ++failedChecks >= 3 ||
            error.toString().contains('Unknown download job ID')) {
          job.state = 'failed';
          job.localError = failureMessage(
            error,
            'Не удалось получить состояние загрузки. Нажмите «Продолжить».',
          );
        }
      }
      notifyListeners();
      if (!job.active) return;
      await Future<void>.delayed(const Duration(seconds: 1));
    }
  }

  Future<void> _update(DownloadJob job, RecordData status) async {
    if (!const {
      'queued',
      'running',
      'waiting',
      'paused',
      'cancelled',
      'failed',
      'completed',
    }.contains(status['state'])) {
      throw const FormatException('Invalid download state');
    }
    final files = (status['files'] as List).cast<String?>().toList();
    if (files.any((path) => path != null && path.trim().isEmpty)) {
      throw const FormatException('Empty download path');
    }
    if (files.length != job.episodes.length ||
        (status['state'] == 'completed' && files.contains(null))) {
      throw const FormatException('Ядро вернуло неполный список серий');
    }
    final metrics = status['episode_progress'];
    final progress = metrics is List && metrics.length == files.length
        ? rows(metrics).map(EpisodeProgress.fromCore).toList()
        : _journalProgress(status, job).map(EpisodeProgress.fromCore).toList();
    var changed = false;
    for (var index = 0; index < files.length; index++) {
      final path = files[index];
      if (path == null || saved.containsKey(path)) continue;
      final stat = _index == null ? null : await File(path).stat();
      saved[path] = {
        'path': path,
        if (stat?.type == FileSystemEntityType.file) 'size': stat!.size,
        if (progress[index].quality case final value?) 'quality': value,
        'downloaded_at': DateTime.now().millisecondsSinceEpoch,
        'anime_id': job.anime['anime_id'],
        'title': job.anime['title'],
        if (job.anime['poster'] != null) 'poster': job.anime['poster'],
        'player': job.player,
        'dubber': job.dubber,
        'episode': job.episodes[index],
        if (job.anime['episode_skips'] case final Map skips
            when skips[job.episodes[index]] is Map)
          'skips': skips[job.episodes[index]],
      };
      changed = true;
    }
    if (changed) unawaited(cachePoster(job.anime));
    if (changed || (_indexDirty && status['state'] == 'completed')) {
      await _persist();
    }
    if (disposed) return;
    job.state = status['state'] as String;
    job.reconnecting = status['reconnecting'] == true;
    job.localError = null;
    job.error = status['error'] as String?;
    job.httpStatus = (status['status'] as num?)?.toInt();
    if (status['created_at'] case final int timestamp) {
      job.createdAt = DateTime.fromMillisecondsSinceEpoch(timestamp);
    }
    job.sampleClock
      ..reset()
      ..start();
    job.lead = status['lead'] as int?;
    job.updateProgress(progress, playable);
    job.attempts =
        (status['attempts_by_episode'] as RecordData?)?.values
            .whereType<int>()
            .fold<int>(0, (a, b) => a + b) ??
        0;
    job.remaining = progress
        .where((episode) => !{'completed', 'cancelled'}.contains(episode.state))
        .length;
    if (job.state == 'completed' || job.state == 'cancelled') {
      jobs.remove(job);
      // Keep the receipt if the library could not be committed.
      if (!_indexDirty) await _removeJournal(job);
      unawaited(refreshStorage());
    }
  }

  Future<void> _removeJournal(DownloadJob job) async {
    try {
      final journal = job.journal;
      if (journal == null) return;
      await journal.delete();
      final command = File('${journal.path}.command');
      if (await command.exists()) await command.delete();
      final marker = File('${journal.path}.interrupted');
      if (await marker.exists()) await marker.delete();
    } on FileSystemException catch (error) {
      if (error.osError?.errorCode != 2) {
        storageError = failureMessage(
          error,
          'Не удалось обновить очередь загрузок.',
        );
      }
    }
  }

  Future<void> retrySave() async {
    if (!canRetrySave || disposed) return;
    await _persist();
    if (!disposed) notifyListeners();
  }

  Future<void> _persist() async {
    final file = _index;
    if (file == null) return;
    _writes = _writes.then((_) async {
      try {
        final next = File('${file.path}.tmp');
        await next.writeAsString(
          jsonEncode(saved.values.toList()),
          flush: true,
        );
        await next.rename(file.path);
        _indexDirty = false;
        if (storageError == _writeError) storageError = null;
        _writeError = null;
      } catch (error) {
        _indexDirty = true;
        storageError = _writeError = failureMessage(
          error,
          'Не удалось сохранить список загрузок.',
        );
        if (!disposed) notifyListeners();
      }
    });
    await _writes;
  }

  void close() {
    disposed = true;
  }
}
