import 'core_api.dart';

Future<RecordData?> readPlayerSettings(
  CoreCall core,
  Future<RecordData?> Function() readLegacy,
) async {
  final snapshot = await core('appSettings', {});
  if (snapshot is! RecordData) return null;
  if (snapshot['stored'] == false) {
    final legacy = await readLegacy();
    if (legacy != null) {
      final migrated = await updatePlayerSettings(core, legacy, ifUnset: true);
      return migrated['settings']?['player'];
    }
  }
  return snapshot['settings']?['player'];
}

Future<RecordData> updatePlayerSettings(
  CoreCall core,
  RecordData player, {
  bool ifUnset = false,
}) async => await core('updateAppSettings', {
  'settings': {'player': player},
  if (ifUnset) 'if_unset': true,
}) as RecordData;

Future<void> savePlayerSettings(
  CoreCall core,
  RecordData previous,
  RecordData values,
) async {
  final patch = Map.fromEntries(
    values.entries.where((e) => previous[e.key] != e.value),
  );
  if (patch.isNotEmpty) await updatePlayerSettings(core, patch);
}
