import 'dart:convert';
import 'dart:ffi';
import 'dart:io';

import 'package:ffi/ffi.dart';

final _library = DynamicLibrary.open(
  Platform.environment['ANIPARSER_POLICY'] ??
      (Platform.isAndroid
          ? 'libaniparser_policy.so'
          : 'out/policy/libaniparser_policy.so'),
);
final _decide = _library
    .lookupFunction<
      Pointer<Utf8> Function(Pointer<Utf8>),
      Pointer<Utf8> Function(Pointer<Utf8>)
    >('aniparser_decide');

final _release = _library
    .lookupFunction<Void Function(Pointer<Utf8>), void Function(Pointer<Utf8>)>(
      'aniparser_free',
    );

T decide<T>(String operation, Map<String, dynamic> input) {
  final bytes = jsonEncode({'op': operation, ...input}).toNativeUtf8();
  try {
    final result = _decide(bytes);
    if (result == nullptr)
      throw FormatException('Invalid Core request: $operation');
    try {
      return jsonDecode(result.toDartString()) as T;
    } finally {
      _release(result);
    }
  } finally {
    malloc.free(bytes);
  }
}
