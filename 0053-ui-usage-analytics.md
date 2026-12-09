# UI usage analytics for Google employees

**Authors:** @shawseanyang @primiano

**Status:** Discussion

As the feature set of the Perfetto UI grows, we need a better understanding of
which parts of the UI are used often and which are hardly used at all. This
will help us prioritize our work and keep unused parts from bitrotting.

To address this, we will add a set of extended analytics, which are enabled
when the user is a Google employee. This RFC describes how the code will gate
them.

## How the extended analytics are gated

Four things work together to keep the extended analytics to Google employees:

1. The extended events have their own type, separate from the existing
   analytics events.
2. Only `core/analytics/` can send them; plugins and the rest of core can't.
3. The function that sends them checks a setting before every send.
4. That setting is only on when the UI can reach Google's internal network.

Each is described below.

**1. The extended events have their own type.** Every extended event will be
one of a fixed list of shapes, defined together in one type,
`AdvancedAnalyticsEvent`. Each shape is a plain object with a `kind` and a
fixed set of fields
([`analytics_impl.ts`](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl.ts#L79-L128)):

```ts
// ui/src/core/analytics/analytics_impl.ts
export type AdvancedAnalyticsEvent =
  | {kind: 'trace_loaded'; traceLoadId; traceFormat; traceSizeBucket; loadMs}
  | {kind: 'plugin_loaded'; traceLoadId; plugin; loadMs; hasTracks}
  | {
      kind: 'plugin_usage';
      reportId;
      traceLoadId;
      intervalMs;
      plugin;
      screenSamples;
      mouseMs;
      interactions;
    };
```

This isn't an interface that other code can implement: the compiler only
accepts objects that match one of the shapes in the list, so adding a new kind
of extended event means changing this type. The type lives in `core/`, next to
the code that sends the events, and the existing analytics events have a
separate type of their own, so the two can't be mixed up.

**2. Only `core/analytics/` can send them.** The extended events are sent with
`logAdvancedEvent`, a `private` method on `AnalyticsImpl`, so not even the rest
of `core/` can call it directly. `AnalyticsInternal` extends the public
`Analytics` interface and is only visible to core. It only exposes
fact-reporting methods such as `traceLoaded(...)` and `trackRegistered(...)`,
and `core/analytics/` decides what extended events to build and send
([`analytics_impl.ts`](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl.ts#L131-L169)):

```ts
// ui/src/public/analytics.ts: what plugins see
export interface Analytics {
  logEvent(event: BasicAnalyticsEvent): void;
  ...
}

// ui/src/core/analytics/analytics_impl.ts: what only core sees
export interface AnalyticsInternal extends Analytics {
  traceLoaded(traceInfo: TraceInfoImpl, loadMs: number, ...): void;
  trackRegistered(traceLoadId: TraceLoadId, pluginId: string): void;
  ...
}
```

Plugins only receive the public `Analytics` interface, and the existing import
rules (`tools/check_imports`) stop them from importing anything under `core/`.
So no plugin can report facts, call `logAdvancedEvent`, or even refer to the
`AdvancedAnalyticsEvent` type.

**3. `logAdvancedEvent` checks the `useAdvancedAnalytics` setting before every
send.** It sends nothing unless the setting is on
([`analytics_impl.ts`](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl.ts#L411-L418)):

```ts
// ui/src/core/analytics/analytics_impl.ts
private logAdvancedEvent(event: AdvancedAnalyticsEvent) {
  if (!this.getPolicy().useAdvancedAnalytics) return;
  ...
}
```

The setting is read on every call, rather than once at startup, because the UI
only learns whether the user is a Google employee shortly after the page
loads
([test](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl_unittest.ts#L136-L148)).
Unit tests check that nothing is sent while the setting is off, so removing
the check would fail CI
([trace/plugin load test](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl_unittest.ts#L130-L134),
[plugin usage test](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl_unittest.ts#L352-L358)).
Plugin usage measurement itself also only runs while `useAdvancedAnalytics` is
on: when it is off, no listeners or timers are attached
([`analytics_impl.ts`](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl.ts#L394-L407),
[test](https://github.com/google/perfetto/blob/f3a66b7b72878642d89202e8964075c32a4c95f7/ui/src/core/analytics/analytics_impl_unittest.ts#L239-L265)).

**4. `useAdvancedAnalytics` is only on for Google employees.** This is the
sequence of calls, from page load to the setting:

1. **The UI fetches the internal extension server's manifest.** On startup,
   the core plugin `dev.perfetto.ExtensionServers` fetches the manifest of the
   embedder's extension server
   ([`ExtensionServers/index.ts`](https://github.com/google/perfetto/blob/b77e5300f18955204b357d5df7cacc205c260227/ui/src/core_plugins/dev.perfetto.ExtensionServers/index.ts#L68)).
   On ui.perfetto.dev, that is Google's internal extension server, configured
   with `authType: 'https_sso'`
   ([`perfetto_ui_embedder.ts`](https://github.com/google/perfetto/blob/b77e5300f18955204b357d5df7cacc205c260227/ui/src/core/embedder/perfetto_ui_embedder.ts#L21-L24)).
2. **The fetch only succeeds for Google employees.** Because of `https_sso`,
   the request is sent with the browser's cookies
   ([`extension_server.ts`](https://github.com/google/perfetto/blob/b77e5300f18955204b357d5df7cacc205c260227/ui/src/core_plugins/dev.perfetto.ExtensionServers/extension_server.ts#L101)).
   The server is only reachable from Google's internal network with Google's
   internal SSO cookies, so for everyone else the fetch fails.
3. **The plugin passes the result to the app.** Core plugins receive the app's
   internal object, `AppImpl`, as `ctx`. The plugin calls
   `AppImpl.setIsInternalUser` on it, with whether the fetch succeeded
   ([`ExtensionServers/index.ts`](https://github.com/google/perfetto/blob/b77e5300f18955204b357d5df7cacc205c260227/ui/src/core_plugins/dev.perfetto.ExtensionServers/index.ts#L73)):

   ```ts
   ctx.setIsInternalUser(embedder.manifest.then((r) => r.ok));
   ```

4. **`AppImpl.setIsInternalUser` uses the result to fill in the active
   policy.** When the result arrives, it rebuilds the policy from it with
   `derivePolicy`, and saves the result for the next visit
   ([`app_impl.ts`](https://github.com/google/perfetto/blob/5ef67cc14be67f88bfeb37800a022cbdfba42dca/ui/src/core/app_impl.ts#L229-L236)).
   `derivePolicy` turns each internal-only feature on for internal users and
   off for everyone else, and `useAdvancedAnalytics` will be one more of its
   fields
   ([`app_impl.ts`](https://github.com/google/perfetto/blob/5ef67cc14be67f88bfeb37800a022cbdfba42dca/ui/src/core/app_impl.ts#L62-L73)):

   ```ts
   function derivePolicy(isInternalUser: boolean): Policy {
     return {
       ...
       useAdvancedAnalytics: isInternalUser,
     };
   }
   ```

5. **The analytics class reads `useAdvancedAnalytics` from the active
   policy.** `AppImpl` gives the analytics class a function that returns the
   active policy, and `logAdvancedEvent` reads `useAdvancedAnalytics` through
   it on every call (part 3), so it always uses the latest result.
6. **Before the result arrives, the policy uses the previous visit's
   result.** If there is none, every internal-only feature, including
   `useAdvancedAnalytics`, is off
   ([`app_impl.ts`](https://github.com/google/perfetto/blob/5ef67cc14be67f88bfeb37800a022cbdfba42dca/ui/src/core/app_impl.ts#L216-L225)).

For everyone else, the fetch fails, the setting stays off, and
`logAdvancedEvent` sends nothing.
