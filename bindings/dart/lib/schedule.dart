import 'core_api.dart';
import 'policy.dart';

typedef ScheduleRow = ({RecordData item, bool header});

List<ScheduleRow> groupSchedule(List<RecordData> items) {
  // Compute calendar days in the caller's timezone, including DST changes.
  List<int> key(RecordData item) {
    final t = item['episodes']?['next_date'];
    if (t is! int || t <= 0 || t > 8640000000000) return [9000000000000, 0];
    final date = DateTime.fromMillisecondsSinceEpoch(t * 1000);
    return [t, date.year * 10000 + date.month * 100 + date.day];
  }

  final groups = decide<List>('schedule', {'entries': items.map(key).toList()});
  return [
    for (final group in groups)
      for (final (index, id) in (group['indices'] as List).indexed)
        (item: items[id as int], header: index == 0),
  ];
}
