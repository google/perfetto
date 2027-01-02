import m, {type Vnode} from 'mithril';
import type {Engine} from '../../trace_processor/engine';
import {NUM, STR_NULL} from '../../trace_processor/query_result';
import {linkify} from '../../widgets/anchor';

enum FtraceEvent {
  CPU_FREQUENCY = 'power/cpu_frequency',
  CPU_IDLE = 'power/cpu_idle',
  DEVFREQ_FREQUENCY = 'devfreq/devfreq_frequency',
  CPUHP_ENTER = 'cpuhp/cpuhp_enter',
  CPUHP_EXIT = 'cpuhp/cpuhp_exit',
  CPUHP_MULTI_ENTER = 'cpuhp/cpuhp_multi_enter',
  PRINT = 'ftrace/print',
  SUSPEND_RESUME = 'power/suspend_resume',
  SCHED_SWITCH = 'sched/sched_switch',
}

// Walk through user's Perfetto Trace Configs and check
// against bare minimum configs that makes Wattson work.
// Add the missing ones to missingEvents, display in UI.
export async function missingWattsonCpuConfigs(
  engine: Engine,
): Promise<string[]> {
  // 1. Determine required events first
  const requiredEvents = new Set<FtraceEvent>([
    FtraceEvent.CPU_FREQUENCY,
    FtraceEvent.CPU_IDLE,
  ]);

  const queryResult = await engine.query(`
    INCLUDE PERFETTO MODULE wattson.device_infos;
    SELECT
      EXISTS (SELECT 1 FROM _use_devfreq_for_calc) AS needs_devfreq,
      extract_metadata('trace_config_pbtxt') AS trace_config;
  `);
  const row = queryResult.firstRow({
    needs_devfreq: NUM,
    trace_config: STR_NULL,
  });

  if (row.needs_devfreq) {
    requiredEvents.add(FtraceEvent.DEVFREQ_FREQUENCY);
  }

  // 2. Check configured events
  const traceConfig = row.trace_config ?? '';

  const foundEvents = new Set<FtraceEvent>();

  if (/cpufreq_period_ms:\s*\d+/.test(traceConfig)) {
    foundEvents.add(FtraceEvent.CPU_FREQUENCY);
  }

  if (/devfreq_period_ms:\s*\d+/.test(traceConfig)) {
    foundEvents.add(FtraceEvent.DEVFREQ_FREQUENCY);
  }

  // below events are included in "freq" Atrace category.
  if (/atrace_categories:\s*"freq"/.test(traceConfig)) {
    foundEvents.add(FtraceEvent.CPU_FREQUENCY);
    foundEvents.add(FtraceEvent.DEVFREQ_FREQUENCY);
    foundEvents.add(FtraceEvent.SUSPEND_RESUME);
    foundEvents.add(FtraceEvent.CPUHP_ENTER);
    foundEvents.add(FtraceEvent.CPUHP_EXIT);
  }

  for (const event of requiredEvents) {
    const eventPattern = new RegExp(`ftrace_events:\\s*"${event}"`);
    if (eventPattern.test(traceConfig)) {
      foundEvents.add(event);
    }
  }

  // 3. Compare required events with found events
  const missingEvents: string[] = [];
  for (const requiredEvent of requiredEvents) {
    if (!foundEvents.has(requiredEvent)) {
      missingEvents.push(requiredEvent);
    }
  }

  return missingEvents;
}

export function createCpuWarnings(missingEvents: string[]): Vnode | undefined {
  const warningMsg: Vnode[] = [];

  if (missingEvents.length > 0) {
    warningMsg.push(
      m(
        '.pf-wattson-warning',
        linkify(
          `See https://source.android.com/docs/core/power/wattson/how-to-wattson for more details on Wattson's required trace configuration. The following ftrace_events are necessary for Wattson to make power estimates:`,
        ),
        m(
          '.pf-wattson-warning__list',
          missingEvents.map((event) => m('li', event)),
        ),
      ),
    );
  }

  return warningMsg.length > 0
    ? m('.pf-wattson-warning', warningMsg)
    : undefined;
}
