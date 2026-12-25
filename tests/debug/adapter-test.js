// A real debugging session with the Nekotia debug adapter (editor/vscode-nekotia/debug-adapter.js):
// make debug → QEMU (headless) → gdb/MI, driven through DAP messages the way VS Code sends them.
// Run with node (or scripts/run-js.sh). Takes a minute the first time: it builds the -O0 kernel.
'use strict';
const path = require('path');
const fs = require('fs');
const { NekotiaDebugSession, parseMiLine, csType, csFunction } = require('../../editor/vscode-nekotia/debug-adapter.js');

const root = path.resolve(__dirname, '..', '..');
let passed = 0, failed = 0;

// Diagnostics only. Keep MI/control and output tails separate so a burst
// of build/serial output cannot erase the connect/resume/stop evidence.
const traceStarted = Date.now();
const miTail = [], outputTail = [];
let traceOrder = 0, phase = 'pure helpers', firstFailure = null, session = null;
function remember(tail, kind, value) {
    const text = String(value);
    tail.push({
        order: ++traceOrder, elapsed: Date.now() - traceStarted, kind,
        text: text.length > 2048 ? '…' + text.slice(-2047) : text,
    });
    if (tail.length > 96) tail.shift();
}
async function dumpFailure() {
    const report = [`debugger failure phase: ${phase}` +
        (firstFailure ? `; first failed check: ${firstFailure}` : '') +
        (session ? `; adapter stopped=${session.stopped}, quietStop=${session.quietStop}` : ''),
        'recent actual DAP/MI and output events (bounded tails):'];
    for (const item of [...miTail, ...outputTail].sort((a, b) => a.order - b.order))
        report.push(`[${item.elapsed}ms #${item.order} ${item.kind}] ${JSON.stringify(item.text)}`);
    // Give the CI stderr pipe a bounded chance to flush before process.exit.
    await Promise.race([
        new Promise((resolve) => process.stderr.write(report.join('\n') + '\n', resolve)),
        new Promise((resolve) => setTimeout(resolve, 1500)),
    ]);
}
function check(cond, name, detail) {
    if (cond) { passed++; console.log(`  ok    ${name}`); } else {
        failed++;
        if (!firstFailure) firstFailure = `${phase}: ${name}`;
        console.log(`  FAIL  ${name}${detail ? '  — ' + String(detail).slice(0, 300) : ''}`);
    }
}
function lineOf(rel, needle) {
    const lines = fs.readFileSync(path.join(root, rel), 'utf8').split('\n');
    const i = lines.findIndex((l) => l.includes(needle));
    if (i < 0) throw new Error(`${needle} not in ${rel}`);
    return i + 1;
}

// ---- pure helpers
const r = parseMiLine('12^done,bkpt={number="3",addr="0xffffffff80001234",line="42",fullname="/a/b c.neko"},x=["1","2"]');
check(r.token === 12 && r.cls === 'done' && r.results.bkpt.number === '3' && r.results.bkpt.fullname === '/a/b c.neko' && r.results.x.length === 2, 'MI parser: tuples, lists, strings');
check(parseMiLine('~"\\320\\277\\321\\200\\320\\270\\n"').text === 'при\n', 'MI parser: octal-escaped UTF-8');
check(csType('unsigned char *') === 'byte*' && csType('Nekotia::OS::Net::Tcb *') === 'Tcb*' && csType('uint64_t') === 'ulong', 'C# type names');
check(csFunction('Nekotia::OS::Commands::Dmesg') === 'Commands.Dmesg' && csFunction('neko::sched::sleep_ms') === 'neko::sched::sleep_ms', 'C# frame names');
check(csFunction('Nekotia::OS::Kernel::MountDisk()::$_1::operator()() const') === 'Kernel.MountDisk (lambda)', 'C# frame names: nekoc lambdas');

(async () => {
    const s = session = new NekotiaDebugSession({
        log: (line) => {
            remember(miTail, 'MI', line);
            if (process.env.NEKO_DAP_LOG) console.error(line);
        },
    });
    const events = [];
    const waiters = [];
    const responses = new Map();
    let seq = 1;
    s.onDidSendMessage((m) => {
        if (m.type === 'event') {
            if (m.event === 'output') {
                // No existing waiter or assertion consumes output events.
                // Retain real output only for the bounded failure report.
                remember(outputTail, `output:${m.body.category || 'console'}`, m.body.output);
                return;
            }
            remember(miTail, 'DAP event', m.event + (m.body?.reason ? ` reason=${m.body.reason}` : ''));
            const w = waiters.find((x) => x.test(m));
            if (w) { waiters.splice(waiters.indexOf(w), 1); w.resolve(m); } else events.push(m);
        } else if (m.type === 'response') {
            const p = responses.get(m.request_seq);
            if (p) { responses.delete(m.request_seq); p(m); }
        }
    });
    const request = (command, args) => new Promise((resolve) => {
        const n = seq++;
        responses.set(n, resolve);
        s.handleMessage({ type: 'request', seq: n, command, arguments: args });
    });
    const waitEvent = (test, ms = 60000) => new Promise((resolve, reject) => {
        const old = events.find(test);
        if (old) { events.splice(events.indexOf(old), 1); resolve(old); return; }
        const w = { test, resolve };
        waiters.push(w);
        setTimeout(() => { const i = waiters.indexOf(w); if (i >= 0) { waiters.splice(i, 1); reject(new Error('timeout waiting for event')); } }, ms);
    });
    const stopped = (ms) => waitEvent((e) => e.event === 'stopped', ms);

    phase = 'initialize';
    const init = await request('initialize', { adapterID: 'nekotia' });
    check(init.success && init.body.exceptionBreakpointFilters.some((f) => f.filter === 'panic'), 'initialize: capabilities and the panic filter');

    const port = 20000 + Math.floor(Math.random() * 20000);
    phase = 'launch';
    const launch = await request('launch', {
        cwd: root, display: false, gdbPort: port,
        // TCG can install kernel breakpoints before the bootloader maps the higher half.
        makeArgs: ['ACCEL=-accel tcg', 'NET_FLAGS=-netdev user,id=net0 -device virtio-net-pci,netdev=net0'],
    });
    check(launch.success, 'launch: make debug, QEMU paused, gdb connected', launch.message);
    if (!launch.success) return finish(s);
    phase = 'wait initialized';
    await waitEvent((e) => e.event === 'initialized');
    phase = 'breakpoint setup';

    const bootVolume = 'kernel/Boot/BootVolume.neko';
    const kernel = path.join(root, bootVolume);
    const kline = lineOf(bootVolume, 'if (Str.Equals(mount.Path, MountPoint))');
    const shell = path.join(root, 'kernel/Shell/Shell.neko');
    const sline = lineOf('kernel/Shell/Shell.neko', 'Log.StopBootCapture();');
    const b1 = await request('setBreakpoints', { source: { path: kernel }, breakpoints: [{ line: kline }] });
    check(b1.success && b1.body.breakpoints[0].verified, 'breakpoint in BootVolume.neko is verified', JSON.stringify(b1.body || b1.message));
    const b2 = await request('setBreakpoints', { source: { path: shell }, breakpoints: [{ line: sline }] });
    check(b2.success && b2.body.breakpoints[0].verified, 'breakpoint in a .neko file is verified', JSON.stringify(b2.body || b2.message));
    const fb = await request('setFunctionBreakpoints', { breakpoints: [{ name: 'Commands.Dmesg' }] });
    check(fb.success && fb.body.breakpoints[0].verified, 'function breakpoint by C# name (Commands.Dmesg)', JSON.stringify(fb.body || fb.message));
    const ex = await request('setExceptionBreakpoints', { filters: ['panic'] });
    check(ex.success, 'exception filter: kernel panic');
    phase = 'configurationDone';
    const configuration = await request('configurationDone', {});
    remember(miTail, 'DAP response', `configurationDone success=${configuration.success}${configuration.message ? ' ' + configuration.message : ''}`);
    if (!configuration.success)
        throw new Error(`configurationDone failed: ${configuration.message || 'no DAP error message'}`);
    phase = 'first BootVolume stop';

    let st = await stopped(120000);
    check(st.body.reason === 'breakpoint', 'stops at the BootVolume.neko breakpoint', JSON.stringify(st.body));
    phase = 'BootVolume inspection';
    const threads = await request('threads', {});
    check(threads.body.threads.length === 4 && threads.body.threads[0].name === 'CPU 0', 'threads are the 4 CPUs', JSON.stringify(threads.body));
    let stack = await request('stackTrace', { threadId: st.body.threadId });
    let top = stack.body.stackFrames[0];
    check(top.name === 'BootVolume.ReportMount' && top.source.path === kernel && top.line === kline, 'top frame: BootVolume.ReportMount at the .neko line', JSON.stringify(top));
    check(stack.body.stackFrames.some((f) => f.name === 'Kernel.Start'), 'the stack reaches Kernel.Start', stack.body.stackFrames.map((f) => f.name).join(' < '));

    const scopes = await request('scopes', { frameId: top.id });
    const locals = await request('variables', { variablesReference: scopes.body.scopes[0].variablesReference });
    const m = locals.body.variables.find((v) => v.name === 'mount');
    check(m && m.type === 'MountInfo' && m.variablesReference > 0, 'locals: `mount` is a MountInfo struct', JSON.stringify(locals.body.variables));
    const dev = locals.body.variables.find((v) => v.name === 'deviceName');
    check(dev && dev.type === 'byte*' && /"vda"/.test(dev.value), 'locals: byte* strings show their text', JSON.stringify(dev));
    if (m) {
        const fields = await request('variables', { variablesReference: m.variablesReference });
        const free = fields.body.variables.find((v) => v.name === 'free_bytes');
        check(free && free.type === 'ulong' && parseInt(free.value, 10) > 0, 'expand m: free_bytes is a ulong > 0', JSON.stringify(fields.body.variables));
    }
    const ev = await request('evaluate', { expression: 'mount.TotalBytes > mount.FreeBytes', frameId: top.id, context: 'watch' });
    check(ev.success && ev.body.result === 'true', 'evaluate a C# expression in the frame', JSON.stringify(ev.body || ev.message));
    const raw = await request('evaluate', { expression: '`info breakpoints', context: 'repl' });
    check(raw.success && /crash::fail/.test(raw.body.result), 'raw gdb command in the Debug Console; panic breakpoints are set', raw.body && raw.body.result);
    const regs = await request('variables', { variablesReference: scopes.body.scopes[1].variablesReference });
    check(regs.body.variables.some((v) => v.name === 'rip' && /^0xffffffff8/.test(v.value)), 'registers scope: rip in the higher half', JSON.stringify(regs.body.variables.slice(0, 2)));

    phase = 'step over';
    await request('next', { threadId: st.body.threadId });
    st = await stopped();
    stack = await request('stackTrace', { threadId: st.body.threadId });
    top = stack.body.stackFrames[0];
    check(st.body.reason === 'step' && top.source?.path === kernel && top.line > kline, 'step over moves to a later line', JSON.stringify(top));

    phase = 'Shell stop';
    await request('continue', { threadId: st.body.threadId });
    st = await stopped(120000);
    stack = await request('stackTrace', { threadId: st.body.threadId });
    top = stack.body.stackFrames[0];
    check(st.body.reason === 'breakpoint' && top.source && top.source.path === shell && top.line === sline, 'stops at the .neko breakpoint (Shell.Run)', JSON.stringify(top));

    // breakpoints can change while the kernel runs
    phase = 'live breakpoint changes';
    await request('continue', { threadId: st.body.threadId });
    await new Promise((r) => setTimeout(r, 500));
    const b3 = await request('setBreakpoints', { source: { path: shell }, breakpoints: [] });
    check(b3.success, 'breakpoints change while the kernel runs');
    check(!events.some((e) => e.event === 'stopped'), 'that does not show up as a stop');

    phase = 'pause';
    await request('pause', { threadId: 1 });
    st = await stopped();
    check(st.body.reason === 'pause', 'pause interrupts the running kernel', JSON.stringify(st.body));

    return finish(s, request);
})().catch(async (e) => {
    console.error(e);
    await dumpFailure();
    // Reuse the adapter's existing shutdown for its own children, never
    // issue additional debugger commands to diagnose a failed event.
    if (session) {
        try {
            await Promise.race([
                session.shutdown(),
                new Promise((resolve) => setTimeout(resolve, 1500)),
            ]);
        } catch (error) {
            console.error('debugger failure cleanup:', error);
        }
        await new Promise((resolve) => setTimeout(resolve, 1500));
        const qemuGone = !session.qemu || session.qemu.exitCode !== null || session.qemu.signalCode !== null;
        console.error(`debugger failure cleanup: QEMU gone=${qemuGone}`);
    }
    process.exit(1);
});

async function finish(s, request) {
    phase = 'disconnect';
    if (request) await request('disconnect', {});
    else await s.shutdown();
    await new Promise((r) => setTimeout(r, 1500));
    const qemuGone = !s.qemu || s.qemu.exitCode !== null || s.qemu.signalCode !== null;
    check(qemuGone, 'disconnect stops QEMU');
    console.log(`debugger tests: ${passed} passed, ${failed} failed`);
    if (failed) await dumpFailure();
    process.exit(failed ? 1 : 0);
}
