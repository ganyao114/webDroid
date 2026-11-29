import { serveWorker } from '../workers/worker_rpc.mjs';
import { saveAppDataArchive } from './app_data.mjs';

serveWorker({ save: changes => saveAppDataArchive(changes, navigator.locks) });
