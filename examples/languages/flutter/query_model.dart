import 'dart:ffi';
import 'dart:io';

import 'package:ffi/ffi.dart';

typedef _QueryNative = Int32 Function(
    Pointer<Utf8>, Uint16, Pointer<Uint8>, UintPtr);
typedef _QueryDart = int Function(
    Pointer<Utf8>, int, Pointer<Uint8>, int);

class CadbSample {
  CadbSample()
      : _query = _openLibrary()
            .lookupFunction<_QueryNative, _QueryDart>(
                'cadb_sample_query_model');

  final _QueryDart _query;

  static DynamicLibrary _openLibrary() {
    if (Platform.isIOS) return DynamicLibrary.process();
    if (Platform.isAndroid) {
      return DynamicLibrary.open('libcadb_language_sample.so');
    }
    throw UnsupportedError('Select the cadb sample library for this platform');
  }

  String queryModel(String host, {int port = 5555}) {
    final nativeHost = host.toNativeUtf8();
    final output = calloc<Uint8>(256);
    try {
      final status = _query(nativeHost, port, output, 256);
      if (status != 0) throw StateError('cadb error: $status');
      return output.cast<Utf8>().toDartString();
    } finally {
      calloc.free(output);
      calloc.free(nativeHost);
    }
  }
}
