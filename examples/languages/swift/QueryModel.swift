import Foundation

// Add cadb_sample.h to the app's bridging header and link cadb_language_sample.
enum CadbSampleError: Error {
    case status(Int32)
}

func queryModel(host: String, port: UInt16 = 5555) -> Result<String, CadbSampleError> {
    var output = [CChar](repeating: 0, count: 256)
    let status = host.withCString { cHost in
        output.withUnsafeMutableBufferPointer { buffer in
            cadb_sample_query_model(cHost, port, buffer.baseAddress!,
                                    buffer.count)
        }
    }
    guard status == 0 else { return .failure(.status(status)) }
    return .success(String(cString: output))
}
