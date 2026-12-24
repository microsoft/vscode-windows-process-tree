import * as assert from 'assert';
import { isMainThread, parentPort, workerData } from 'worker_threads';
import { getProcessList, setOwnerOnlyAcl } from './index';

if (!isMainThread) {
  if (workerData?.aclPath) {
    // Exit before the event loop can deliver the queued rejections.
    for (let i = 0; i < 64; i++) {
      void setOwnerOnlyAcl(workerData.aclPath);
    }
    process.exit(0);
  }

  new Promise(resolve => {
    getProcessList(process.pid, (list) => {
      assert.notStrictEqual(list, undefined);
      assert.strictEqual(list!.length >= 1, true);
      assert.strictEqual(list![0].name, 'node.exe');
      assert.strictEqual(list![0].pid, process.pid);
      assert.strictEqual(list![0].memory, undefined);
      assert.strictEqual(list![0].commandLine, undefined);
      resolve(true);
    });
  }).then((res) => {
    assert.strictEqual(res, true);
    parentPort?.postMessage('done');
  }, () => {
    parentPort?.postMessage('fail');
  });
}
