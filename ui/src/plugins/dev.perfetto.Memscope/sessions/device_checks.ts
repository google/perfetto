// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import protos from '../../../protos';
import {errResult, okResult, type Result} from '../../../base/result';
import type {AdbDevice} from '../../dev.perfetto.RecordTraceV2/adb/adb_device';
import {openAdbConsumerIpc} from '../../dev.perfetto.RecordTraceV2/adb/adb_tracing_session';
import type {TracedWebsocketTarget} from '../../dev.perfetto.RecordTraceV2/traced_over_websocket/traced_websocket_target';
import type {TracingProtocol} from '../../dev.perfetto.RecordTraceV2/tracing_protocol/tracing_protocol';

// CloneSession was introduced in Perfetto v32 / Android 14 (API 34).
const MIN_ANDROID_API_FOR_CLONE_SESSION = 34;

interface AndroidVersionInfo {
  readonly release?: string;
  readonly sdk?: number;
}

async function readAndroidVersion(
  device: AdbDevice,
): Promise<AndroidVersionInfo> {
  try {
    const [releaseRes, sdkRes] = await Promise.all([
      device.shell('getprop ro.build.version.release'),
      device.shell('getprop ro.build.version.sdk'),
    ]);
    const release =
      releaseRes.ok && releaseRes.value.trim() !== ''
        ? releaseRes.value.trim()
        : undefined;
    const parsedSdk = sdkRes.ok
      ? Number.parseInt(sdkRes.value.trim(), 10)
      : Number.NaN;
    const sdk = Number.isFinite(parsedSdk) ? parsedSdk : undefined;
    return {release, sdk};
  } catch {
    return {};
  }
}

async function readTracedVersion(
  consumerIpc: TracingProtocol,
): Promise<string | undefined> {
  if (!consumerIpc.hasMethod('QueryServiceState')) {
    return undefined;
  }
  try {
    const resp = await consumerIpc.invokeStreaming(
      'QueryServiceState',
      new protos.QueryServiceStateRequest({sessionsOnly: true}),
    ).promise;
    const version = resp.serviceState?.tracingServiceVersion ?? undefined;
    return version !== undefined && version !== '' ? version : undefined;
  } catch {
    return undefined;
  }
}

function formatAndroidVersion(info: AndroidVersionInfo): string | undefined {
  if (info.release !== undefined && info.sdk !== undefined) {
    return `Android ${info.release} (API ${info.sdk})`;
  }
  if (info.sdk !== undefined) {
    return `Android API ${info.sdk}`;
  }
  if (info.release !== undefined) {
    return `Android ${info.release}`;
  }
  return undefined;
}

/**
 * Verifies that an Android device runs a traced service with the capabilities
 * required by Memscope (specifically CloneSession for live snapshots).
 */
export async function checkAndroidDeviceSupport(
  device: AdbDevice,
): Promise<Result<void>> {
  const ipcStatus = await openAdbConsumerIpc(device);
  if (!ipcStatus.ok) {
    const version = await readAndroidVersion(device);
    if (
      version.sdk !== undefined &&
      version.sdk < MIN_ANDROID_API_FOR_CLONE_SESSION
    ) {
      const detected = formatAndroidVersion(version);
      return errResult(
        'This device is not supported by Memscope. Live memory monitoring ' +
          'requires Android 14 (API 34) or newer with traced CloneSession ' +
          `support.${detected !== undefined ? ` Detected: ${detected}.` : ''}`,
      );
    }
    try {
      const pidRes = await device.shell('pidof traced');
      if (pidRes.ok && !Number.isFinite(Number.parseInt(pidRes.value, 10))) {
        return errResult(
          'traced is not running on this device. ' +
            'Try running `adb shell setprop persist.traced.enable 1`.',
        );
      }
    } catch {
      // Fall through to socket error below.
    }
    return errResult(`Failed to connect to traced: ${ipcStatus.error}`);
  }

  using consumerIpc = ipcStatus.value;
  if (consumerIpc.hasMethod('CloneSession')) {
    return okResult(undefined);
  }

  const [version, tracedVersion] = await Promise.all([
    readAndroidVersion(device),
    readTracedVersion(consumerIpc),
  ]);
  const parts: string[] = [];
  const androidStr = formatAndroidVersion(version);
  if (androidStr !== undefined) {
    parts.push(androidStr);
  }
  if (tracedVersion !== undefined) {
    parts.push(`traced ${tracedVersion}`);
  }
  const detectedSuffix =
    parts.length > 0 ? ` Detected: ${parts.join(', ')}.` : '';

  return errResult(
    'This device is not supported by Memscope. Live memory monitoring ' +
      'requires a traced service with CloneSession support ' +
      `(Android 14 / API 34+ or Perfetto v32+).${detectedSuffix}`,
  );
}

/**
 * Verifies that a Linux traced websocket target supports CloneSession.
 */
export async function checkLinuxTargetSupport(
  target: TracedWebsocketTarget,
): Promise<Result<void>> {
  const hasClone = await target.hasMethod('CloneSession');
  if (!hasClone.ok) {
    return errResult(`Failed to query traced capabilities: ${hasClone.error}`);
  }
  if (hasClone.value) {
    return okResult(undefined);
  }
  const svcState = await target.getServiceState();
  const version = svcState.ok
    ? (svcState.value.tracingServiceVersion ?? undefined)
    : undefined;
  const detectedSuffix =
    version !== undefined && version !== ''
      ? ` Detected: traced ${version}.`
      : '';
  return errResult(
    'This traced service is not supported by Memscope. Live memory ' +
      'monitoring requires CloneSession support (Perfetto v32+).' +
      detectedSuffix,
  );
}
