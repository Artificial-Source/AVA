import assert from 'node:assert/strict'
import { type ChildProcessWithoutNullStreams, spawn } from 'node:child_process'
import { once } from 'node:events'
import { chmodSync, mkdirSync, mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { isAbsolute, join } from 'node:path'
import { test } from 'node:test'
import { RpcSession } from '../src/shared/rpc-session.ts'

const enabled = process.env.AVA_DESKTOP_RPC_SMOKE === '1'
// Fake time cannot drive the external AVA process. Real deadlines only bound hung I/O and exit.
const RPC_DEADLINE_MS = 30_000
const EXIT_GRACE_MS = 1500

async function waitForExit(child: ChildProcessWithoutNullStreams): Promise<boolean> {
  if (child.exitCode !== null || child.signalCode !== null) {
    return true
  }
  const signal = AbortSignal.timeout(EXIT_GRACE_MS)
  try {
    await once(child, 'exit', { signal })
    return true
  } catch (error) {
    if (!signal.aborted) {
      throw error
    }
    return false
  }
}

async function stopChild(child: ChildProcessWithoutNullStreams) {
  try {
    if (child.pid === undefined) {
      return // Spawn failed.
    }
    if (child.stdin.writable) {
      child.stdin.end()
    }
    for (const signal of ['SIGTERM', 'SIGKILL'] as const) {
      if (await waitForExit(child)) {
        return
      }
      child.kill(signal)
    }
    if (!await waitForExit(child)) {
      child.unref()
      assert.fail('AVA did not exit after SIGKILL')
    }
  } finally {
    child.stdin.destroy()
    child.stdout.destroy()
    child.stderr.destroy()
  }
}

test('opt-in real RPC smoke against an explicit AVA binary', { skip: !enabled }, async (t) => {
  const binary = process.env.AVA_DESKTOP_BINARY
  assert.ok(binary && isAbsolute(binary), 'set AVA_DESKTOP_BINARY to an absolute built ava executable')
  const root = mkdtempSync(join(tmpdir(), 'ava-desktop-rpc-smoke-'))
  t.after(() => rmSync(root, { recursive: true, force: true }))
  const home = join(root, 'home')
  const config = join(root, 'config')
  const state = join(root, 'state')
  const data = join(root, 'data')
  const workspace = join(root, 'workspace')
  for (const directory of [home, config, state, data, workspace, join(config, 'ava')]) {
    mkdirSync(directory, { recursive: true })
  }
  chmodSync(join(config, 'ava'), 0o700)
  const env: NodeJS.ProcessEnv = {
    ...process.env,
    HOME: home,
    XDG_CONFIG_HOME: config,
    XDG_STATE_HOME: state,
    XDG_DATA_HOME: data,
    NO_COLOR: '1'
  }
  delete env.AVA_DESKTOP_BINARY
  const child = spawn(binary, ['--rpc', '--offline'], {
    cwd: workspace,
    env,
    stdio: ['pipe', 'pipe', 'pipe'],
    shell: false
  })
  const session = new RpcSession({
    write: (bytes) => {
      child.stdin.write(bytes)
    }
  })
  const fail = (error: Error) => session.fail(error)
  child.on('error', fail)
  child.stdin.on('error', fail)
  child.stdout.on('error', fail)
  child.stderr.on('error', fail)
  child.stderr.resume()
  child.once('exit', (code, signal) => {
    session.fail(new Error(`AVA RPC process exited: ${signal ?? code}`))
  })
  child.stdout.on('data', (chunk: Buffer) => {
    session.handleStdout(chunk)
  })
  child.stdout.on('end', () => {
    session.handleStdoutEnd()
  })
  // One deadline for the entire exchange, including startup and every pending request.
  const watchdog = setTimeout(() => {
    session.fail(new Error(`AVA RPC smoke timed out after ${RPC_DEADLINE_MS} ms`))
  }, RPC_DEADLINE_MS)
  try {
    const protocol = await session.request('get_protocol')
    assert.equal(protocol.protocol_version, 1)
    const stateResult = await session.request('get_state')
    assert.equal(typeof stateResult.workspace_dir, 'string')
    assert.equal(typeof stateResult.session_id, 'string')
    const initialSessionId = String(stateResult.session_id)
    const models = await session.request('list_models')
    assert.ok(Array.isArray(models.models))
    const messages = await session.request('get_messages')
    assert.ok(Array.isArray(messages.messages))
    const created = await session.request('new_session')
    assert.equal(typeof created.session_id, 'string')
    assert.notEqual(created.session_id, initialSessionId)
    const listed = await session.request('list_sessions')
    assert.ok(Array.isArray(listed.sessions))
    const opened = await session.request('open_session', { session_id: initialSessionId })
    assert.equal(opened.session_id, initialSessionId)
  } finally {
    clearTimeout(watchdog)
    await stopChild(child)
  }
  assert.equal(child.signalCode, null, 'AVA should exit on stdin EOF without a signal')
  assert.equal(child.exitCode, 0, 'AVA should exit cleanly')
})
