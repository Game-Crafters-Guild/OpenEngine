#!/usr/bin/env python3
"""Exercise the patched mailbox callbacks across asyncify and pthread lifetimes."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

PATCHER = Path(__file__).with_name("patch_check_mailbox.py")
# The relevant emitted-runtime shape, with controllable scheduling and thread
# identity. The assertions exercise callbacks after applying the real patcher.
RUNTIME = '''
const assert = require("node:assert/strict");
const pending = [];
const calls = [];
let currentThread = 101;
const Asyncify = {state: 0, currData: null, exportCallStack: []};
const setTimeout = (callback) => pending.push(callback);
const _pthread_self = () => currentThread;
const callUserCallback = (callback) => callback();
const __emscripten_thread_mailbox_await = (thread) => calls.push(["await", thread]);
const __emscripten_check_mailbox = () => calls.push(["pump", currentThread]);
var checkMailbox=()=>{var pthread_ptr=_pthread_self();if(!pthread_ptr)return;
callUserCallback(()=>{__emscripten_thread_mailbox_await(pthread_ptr);__emscripten_check_mailbox()})};
const runNext = () => { assert.ok(pending.length); pending.shift()(); };
'''
# The same entries as a Debug link writes them: spaced, commented, with semicolons.
DEBUG_ENTRIES = '''
var checkMailbox = /** @suppress {checkTypes} */ () => {
  // checkMailbox can be called after the pthread has shut down.
  var pthread_ptr = _pthread_self();
  if (!pthread_ptr) return;
  callUserCallback(() => {
    // Wait for a notification before processing the mailbox.
    __emscripten_thread_mailbox_await(pthread_ptr);
    __emscripten_check_mailbox();
  });
};
'''
MINIFIED_ENTRIES = '''var checkMailbox=()=>{var pthread_ptr=_pthread_self();if(!pthread_ptr)return;
callUserCallback(()=>{__emscripten_thread_mailbox_await(pthread_ptr);__emscripten_check_mailbox()})};
'''


@unittest.skipUnless(shutil.which("node"), "Node is required to exercise the emitted runtime")
class MailboxPatchTests(unittest.TestCase):
    RUNTIME = RUNTIME

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / "WebEditor.js"
        self.path.write_text(self.RUNTIME)
        self.patch()

    def patch(self):
        result = self.run_patcher()
        self.assertEqual(result.returncode, 0, result.stderr)

    def run_patcher(self):
        return subprocess.run([sys.executable, str(PATCHER), str(self.path)],
                              capture_output=True, text=True)

    def run_case(self, case):
        result = subprocess.run(["node", "-e", self.path.read_text() + case],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_idle_thread_pumps_from_a_fresh_task(self):
        self.run_case('''
checkMailbox(); assert.deepEqual(calls, []);
runNext(); assert.deepEqual(calls, []);
runNext(); assert.deepEqual(calls, [["await", 101], ["pump", 101]]);
''')

    def test_delayed_callback_does_not_use_an_exited_thread(self):
        self.run_case('''
checkMailbox(); runNext(); currentThread = 0;
runNext(); assert.deepEqual(calls, []); assert.equal(pending.length, 0);
''')

    def test_delayed_callback_does_not_cross_worker_reuse(self):
        self.run_case('''
checkMailbox(); runNext(); currentThread = 202;
runNext(); assert.deepEqual(calls, []);
checkMailbox(); runNext(); runNext();
assert.deepEqual(calls, [["await", 202], ["pump", 202]]);
''')

    def test_suspended_continuation_defers_the_outer_pump(self):
        self.run_case('''
Asyncify.currData = 123; checkMailbox(); runNext();
assert.deepEqual(calls, []); assert.equal(pending.length, 1);
Asyncify.currData = null; runNext(); runNext();
assert.deepEqual(calls, [["await", 101], ["pump", 101]]);
''')

    def test_nested_wasm_entry_defers_the_inner_pump(self):
        self.run_case('''
checkMailbox(); runNext(); Asyncify.exportCallStack.push("frame");
runNext(); assert.deepEqual(calls, []);
Asyncify.exportCallStack.pop(); runNext();
assert.deepEqual(calls, [["await", 101], ["pump", 101]]);
''')

    def test_thread_reuse_during_suspension_drops_the_old_callback(self):
        self.run_case('''
checkMailbox(); runNext(); Asyncify.state = 1;
runNext(); assert.deepEqual(calls, []);
currentThread = 202; Asyncify.state = 0;
runNext(); assert.deepEqual(calls, []); assert.equal(pending.length, 0);
''')

    def test_reapplying_patch_is_idempotent(self):
        original = self.path.read_text()
        self.patch()
        self.assertEqual(self.path.read_text(), original)

    def test_glue_without_the_entries_is_refused_with_the_fix(self):
        self.path.write_text(self.RUNTIME.replace("checkMailbox", "pumpMailbox"))
        result = self.run_patcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("found 0. The emscripten glue changed: find the checkMailbox declaration in that file "
                      "and update kAnchor", result.stderr)

    def test_glue_with_a_second_entry_is_refused(self):
        self.path.write_text(self.RUNTIME + "var checkMailbox=()=>{};\n")
        self.assertEqual(self.run_patcher().returncode, 1)

    def test_line_ends_are_kept(self):
        for newline in (b"\n", b"\r\n"):
            self.path.write_bytes(self.RUNTIME.encode().replace(b"\n", newline))
            self.patch()
            data = self.path.read_bytes()
            self.assertEqual(data.count(b"\r\n"), data.count(b"\n") if newline == b"\r\n" else 0)
            self.assertNotIn(b"\r\r", data)


class DebugGlueMailboxPatchTests(MailboxPatchTests):
    """The cases above on the glue of a Debug link."""
    RUNTIME = RUNTIME.replace(MINIFIED_ENTRIES, DEBUG_ENTRIES)


if __name__ == "__main__":
    unittest.main()
