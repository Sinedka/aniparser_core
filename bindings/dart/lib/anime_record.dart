import 'core_api.dart';

RecordData card(RecordData item) => {...item, ...?item['anime'] as RecordData?};
String titleOf(RecordData item) =>
    item['title'] as String? ?? 'Аниме №${item['anime_id']}';

Iterable<Uri> posterUrls(RecordData item) sync* {
  final poster = item['poster'] as RecordData?;
  for (final size in ['huge', 'big', 'medium', 'small']) {
    final path = poster?[size];
    if (path is! String || path.isEmpty) continue;
    final url = Uri.tryParse(path.startsWith('//') ? 'https:$path' : path);
    if (url != null &&
        url.hasAuthority &&
        (url.scheme == 'https' || url.scheme == 'http')) {
      yield url;
    }
  }
}
