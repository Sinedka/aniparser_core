typedef RecordData = Map<String, dynamic>;
typedef CoreCall = Future<dynamic> Function(String method, RecordData args);

typedef CachedResult = void Function(dynamic data);
typedef RefreshingCoreCall = Future<dynamic> Function(
  String method,
  RecordData args, {
  CachedResult? onCached,
});

Future<dynamic> loadCore(
  CoreCall core,
  String method,
  RecordData args,
  CachedResult onCached,
) => core is RefreshingCoreCall
    ? core(method, args, onCached: onCached)
    : core(method, args);

List<RecordData> rows(dynamic data) => (data as List).cast<RecordData>();
