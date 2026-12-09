import { execFile, execFileSync, spawn } from 'node:child_process';
import { createInterface } from 'node:readline';
import { promisify } from 'node:util';
import path from 'node:path';
import os from 'node:os';
import fs from 'node:fs';
import { fileURLToPath } from 'node:url';
import type { NativeInfo } from './model.js';
import { PRESET } from './model.js';
export const exec = promisify(execFile);
export const TOOL_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
export const helperPath = (root = TOOL_ROOT): string => path.join(root, 'native', 'windows-helper.exe');
export const powershell = (): string => path.join(process.env.SystemRoot ?? 'C:\\Windows', 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe');
export const localRoot = (): string => path.join(process.env.LOCALAPPDATA ?? os.homedir(), 'ElectronBenchmarks');
export function inspect(pid = process.pid, root = TOOL_ROOT): NativeInfo {
  return JSON.parse(execFileSync(helperPath(root), [String(pid)], { encoding: 'utf8', windowsHide: true, timeout: 15_000 }));
}
export function assertPriority(info: NativeInfo): void {
  if (info.cpuPriority !== 32 || info.ioPriority !== 2 || info.memoryPriority !== 5) throw Error(`Unexpected priority for PID ${info.pid}: CPU=${info.cpuPriority}, IO=${info.ioPriority}, memory=${info.memoryPriority}; expected 32/2/5`);
}
export function assertDesktop(info: NativeInfo): void {
  if (info.elevated) throw Error('Run benchmarks from a non-elevated terminal.');
  if (info.desktop !== 'Default' || info.sessionId === 0 || info.interactiveSessions !== 1 || !info.userSid) throw Error('An unlocked, exclusive interactive Windows desktop is required. Sign out other users.');
  assertPriority(info);
}

export async function holdDesktop(root = TOOL_ROOT, spawnHelper = spawn) {
  const child = spawnHelper(helperPath(root), ['--hold-desktop'], {
    detached: true, windowsHide: true, stdio: 'pipe'
  });
  const replies = createInterface({ input: child.stdout });
  let stderr = '', problem: Error | undefined, stopping = false;
  child.stderr.setEncoding('utf8').on('data', chunk => { stderr += chunk; });
  child.on('error', error => { problem ??= error; });
  // EOF normally releases the request. A failed write can occur if WTS has
  // already ended the helper, so use its exit and stderr for the diagnosis.
  child.stdin.on('error', () => {});
  const closed = new Promise<void>(resolve => child.once('close', (code, signal) => {
    if (!stopping) problem ??= Error(stderr.trim() || `Windows desktop guard exited (${signal ?? code}).`);
    replies.close();
    resolve();
  }));
  const check = () => { if (problem) throw problem; };
  const expect = async (expected: string[], query = false) => {
    check();
    return new Promise<string>((resolve, reject) => {
      const complete = (response: string | Error) => {
        clearTimeout(timer);
        replies.off('line', onLine);
        child.off('close', onClose);
        if (response instanceof Error) { problem ??= response; reject(problem); }
        else resolve(response);
      };
      const onLine = (line: string) => complete(expected.includes(line) ? line : Error('Unexpected Windows desktop guard response.'));
      const onClose = () => complete(problem ?? Error('Windows desktop guard closed before responding.'));
      const timer = setTimeout(() => complete(Error('Windows desktop guard timed out waiting for a response.')), 10_000);
      replies.once('line', onLine);
      child.once('close', onClose);
      if (query) child.stdin.write('?');
    });
  };
  const stop = async () => {
    if (stopping) return closed;
    stopping = true;
    child.stdin.end();
    const timer = setTimeout(() => child.kill(), 5_000);
    try { await closed; }
    finally { clearTimeout(timer); }
  };
  let holdingPower: boolean;
  try { holdingPower = await expect(['ready', 'watching']) === 'ready'; }
  catch (error) { await stop(); throw error; }
  return { holdingPower, check, verify: async () => { await expect(['unlocked'], true); }, stop };
}

export function systemCpu(a: NativeInfo, b: NativeInfo): number {
  const total = BigInt(b.kernelTime) - BigInt(a.kernelTime) + BigInt(b.userTime) - BigInt(a.userTime);
  const idle = BigInt(b.idleTime) - BigInt(a.idleTime);
  if (total <= 0n || idle < 0n || idle > total) throw Error('Invalid system CPU counters');
  return Number(total - idle) / Number(total) * 100;
}
export async function sleep(ms: number, check: () => void): Promise<void> {
  const end = Date.now() + ms;
  do { check(); await new Promise(resolve => setTimeout(resolve, Math.min(250, Math.max(0, end - Date.now())))); } while (Date.now() < end);
  check();
}
export async function waitIdle(logFile: string, check: () => void, progress: (message: string) => void): Promise<NativeInfo> {
  try {
    const { stdout } = await exec(powershell(), ['-NoProfile', '-NonInteractive', '-Command', "Get-CimInstance Win32_PerfFormattedData_PerfDisk_PhysicalDisk -OperationTimeoutSec 5 | Select-Object Name,DiskReadBytesPersec,DiskWriteBytesPersec,CurrentDiskQueueLength | ConvertTo-Json -Compress"], { timeout: 15_000, windowsHide: true });
    fs.appendFileSync(logFile, JSON.stringify({ time: new Date().toISOString(), diskActivityBeforeIdle: JSON.parse(stdout || 'null') }) + '\n');
  } catch (error) { fs.appendFileSync(logFile, JSON.stringify({ diskActivityUnavailable: String(error) }) + '\n'); }
  return waitForIdleReadings(logFile, check, progress);
}

export async function waitForIdleReadings(logFile: string, check: () => void, progress: (message: string) => void,
  ops = { inspect, sleep }): Promise<NativeInfo> {
  const started = Date.now(); let previous = ops.inspect(); let stable = 0;
  const recent: number[] = [];
  let waitingForBoot = previous.uptimeSeconds < PRESET.minimumBootSeconds;
  const showProgress = (uptimeSeconds: number) => {
    const remaining = Math.max(0, Math.ceil(PRESET.minimumBootSeconds - uptimeSeconds));
    const elapsed = Math.min(PRESET.minimumBootSeconds, Math.floor(uptimeSeconds));
    const boot = waitingForBoot ? `boot wait ${elapsed}/${PRESET.minimumBootSeconds} s elapsed, ${remaining} s remaining; ` : '';
    waitingForBoot = remaining > 0;
    const readings = recent.length ? recent.map(cpu => `${cpu.toFixed(1)}%`).join(', ') : 'pending';
    progress(`${boot}CPU readings ${readings} (limit ≤ ${PRESET.cpuLimit}%); ${PRESET.idleReadings - stable} more consecutive qualifying readings needed`);
  };
  showProgress(previous.uptimeSeconds);
  while (Date.now() - started < PRESET.idleTimeoutMs) {
    await ops.sleep(PRESET.idleIntervalMs, check);
    const current = ops.inspect(); assertDesktop(current);
    const cpu = systemCpu(previous, current); previous = current;
    stable = current.uptimeSeconds >= PRESET.minimumBootSeconds && cpu <= PRESET.cpuLimit ? stable + 1 : 0;
    fs.appendFileSync(logFile, JSON.stringify({ time: new Date().toISOString(), cpuPercentMachine: cpu, uptimeSeconds: current.uptimeSeconds, stable, observerIo: { readBytes: current.readBytes, writeBytes: current.writeBytes } }) + '\n');
    recent.push(cpu);
    if (recent.length > PRESET.idleReadings) recent.shift();
    showProgress(current.uptimeSeconds);
    if (stable >= PRESET.idleReadings) return current;
  }
  throw Error('Environment did not become idle within 20 minutes; no sample was taken.');
}
export async function environment(): Promise<Record<string, unknown>> {
  const info = inspect(); assertDesktop(info);
  const script = "$ErrorActionPreference='Stop'; [Console]::OutputEncoding=[System.Text.UTF8Encoding]::new($false); $os=Get-CimInstance Win32_OperatingSystem; $sys=Get-CimInstance Win32_ComputerSystem; $disks=Get-CimInstance Win32_DiskDrive; $power=powercfg /getactivescheme; [ordered]@{os=$os.Caption;build=$os.BuildNumber;manufacturer=$sys.Manufacturer;model=$sys.Model;disks=@($disks|Select-Object Model,MediaType,Size,Index);power=@($power)}|ConvertTo-Json -Depth 4 -Compress";
  const { stdout } = await exec(powershell(), ['-NoProfile', '-NonInteractive', '-Command', script], { windowsHide: true, timeout: 30_000 });
  return { ...JSON.parse(stdout.replace(/^\uFEFF/, '')), platform: process.platform, architecture: process.arch, node: process.version, cpus: os.cpus(), memoryBytes: os.totalmem(), controller: info };
}

// Constant script + environment variables avoid injecting CLI paths into PowerShell code.
export async function startup(action: 'check' | 'install' | 'remove', command: string): Promise<void> {
  await updateStartupEntry(action, command, 'Software\\Microsoft\\Windows\\CurrentVersion\\Run');
}

export async function updateStartupEntry(action: 'check' | 'install' | 'remove', command: string, subkey: string): Promise<void> {
  if (action !== 'remove' && command.length > 260) throw Error('Persistent run path is too long for the Windows Run entry (260 characters).');
  const script = `
    $ErrorActionPreference = 'Stop'
    $subkey = $env:BENCH_STARTUP_SUBKEY
    $key = "HKCU:\\$subkey"
    $name = 'ElectronBenchmarks'
    $command = $env:BENCH_STARTUP_COMMAND
    $old = $null
    $exists = $false
    $entry = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($subkey)
    if ($null -ne $entry) {
      try {
        $old = $entry.GetValue($name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        $exists = $null -ne $old -or $entry.GetValueNames() -contains $name
      } finally {
        $entry.Dispose()
      }
    }
    if ($exists -and ($old -isnot [string] -or $old -cne $command)) {
      throw 'Another command occupies HKCU Run/ElectronBenchmarks. The entry was left untouched.'
    }
    switch ($env:BENCH_STARTUP_ACTION) {
      'install' {
        if (!(Test-Path -LiteralPath $key)) { New-Item -Path $key | Out-Null }
        New-ItemProperty -LiteralPath $key -Name $name -Value $command -PropertyType String -Force | Out-Null
      }
      'remove' {
        if ($null -ne $old -and $old -ceq $command) { Remove-ItemProperty -LiteralPath $key -Name $name }
      }
    }
  `;
  await exec(powershell(), ['-NoProfile', '-NonInteractive', '-Command', script], { env: { ...process.env, BENCH_STARTUP_ACTION: action, BENCH_STARTUP_COMMAND: command, BENCH_STARTUP_SUBKEY: subkey }, windowsHide: true, timeout: 15_000 });
}
export function startupCommand(node: string, cli: string, visible = true): string {
  for (const value of [node, cli]) if (/["\r\n\0%]/.test(value)) throw Error('Cold-run paths cannot contain quotes, newlines or percent signs.');
  const command = `"${node}" "${cli}" --continue-cold`;
  return visible ? `cmd.exe /d /v:off /c start "Electron Benchmarks" ${command}` : command;
}
export async function reboot(): Promise<void> {
  await exec(path.join(process.env.SystemRoot ?? 'C:\\Windows', 'System32', 'shutdown.exe'), ['/r', '/t', '0'], { windowsHide: true, timeout: 10_000 });
}
