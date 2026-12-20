import { NativeModules } from 'react-native';

type CadbNativeModule = {
  queryModel(host: string, port: number): Promise<string>;
};

// Register a native module on iOS and Android that forwards to
// cadb_sample_query_model. The native call must run off the UI thread.
const Cadb = NativeModules.Cadb as CadbNativeModule;

export async function queryModel(host: string, port = 5555): Promise<string> {
  return Cadb.queryModel(host, port);
}
