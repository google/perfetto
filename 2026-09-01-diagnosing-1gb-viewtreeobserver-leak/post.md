---
hidden: true
title: Diagnosing a 1 GB ViewTreeObserver Memory Leak with Perfetto
author: @goldenluk
summary: How a single background scrim view silently leaked nearly 1 GB of UI hierarchies in production, and how we diagnosed and fixed it using Perfetto.
cover: cover.png
---

A background scrim view—just a semi-transparent overlay that dims content behind a modal or drawer—ended up retaining nearly 900 MB of memory in a production Android app. Over 58 open-and-dismiss cycles, it pinned 58 dead view hierarchies and 50 high-resolution `Bitmap` buffers in a process whose Java heap was only 83 MB.

The culprit was a [ViewTreeObserver](https://developer.android.com/reference/kotlin/android/view/ViewTreeObserver) listener that never got unregistered. We've seen this same class of leak repeatedly across large Android apps (from 12.8 MB of stranded image thumbnails to 61.1 MB of orphaned audio player UI to this ~900 MB scrim bug), usually because of AOSP lifecycle details that aren't obvious from the public API.

## Why ViewTreeObserver outlives your View

A `ViewTreeObserver` isn't owned by an individual `View`. Once a view is attached, every view in the same `ViewRoot` shares the hierarchy's `ViewTreeObserver`. Registering a listener from a short-lived component like a [Fragment](https://developer.android.com/reference/androidx/fragment/app/Fragment) attaches that callback to the window root instead. If the listener captures the `Fragment` (or any view inside it) and isn't removed during teardown, the window keeps the destroyed `Fragment` and its entire view hierarchy alive for as long as the window exists.

![Figure 1: Retention path diagram](path.png)
*Figure 1: Retention path showing how ViewTreeObserver at the ViewRootImpl window root retains a destroyed Fragment and its view hierarchy.*

## Finding the leak in Perfetto

When automated telemetry flagged creeping memory in this app, we pulled a [Java heap graph](https://perfetto.dev/docs/data-sources/java-heap-profiler) and opened it in Perfetto.

### Spotting the leak column in the flamegraph

Opening **Heapdump Explorer** in the left sidebar and switching to the **Flamegraph** tab (**Top Down** view) pointed straight to the leak:

![Figure 2: Perfetto Heap Profile Flamegraph](flamegraph.png)
*Figure 2: Perfetto Heap Profile Flamegraph (Top Down view) showing ViewTreeObserver leading into ScrimView$$ExternalSyntheticLambda0 taking up ~95% of the heap.*

Instead of memory spreading out across features, almost the entire ~1 GB retained footprint formed a single column down from the window hierarchy: `View$AttachInfo` -> `ViewTreeObserver` -> `ViewTreeObserver$CopyOnWriteArray` -> `...` -> `ScrimView$$ExternalSyntheticLambda0 [58 instances]` -> `ScrimView [58 instances]`.

In Kotlin, lambdas and method references like `this::recomputeScrim` capture an implicit reference to the enclosing `this` (`ScrimView`). Each time the overlay opened and closed without unregistering `recomputeScrimListener`, `ViewTreeObserver.mOnPreDrawListeners` held onto another dead `ScrimView`. Because `ScrimView.mParent` chains all the way up through the view hierarchy to `FragmentManager`, each leaked scrim view pinned a destroyed `Fragment`, its `ViewModel`, and its child views. After 58 cycles, those 58 dead UI trees were stranding 50 [`Bitmap`](https://developer.android.com/reference/android/graphics/Bitmap) buffers totaling ~898.5 MB of native graphics memory.

### Why `onDetachedFromWindow()` didn't unregister it

Looking at `ScrimView.kt`, the author *had* tried to unregister the listener on detach:

```kotlin
// Buggy listener lifecycle in ScrimView.kt
fun updateListener() {
    if (isAttachedToWindow && overrideOpacity == null) {
        if (!isRecomputeScrimListenerAttached) {
            viewTreeObserver.addOnPreDrawListener(recomputeScrimListener)
            isRecomputeScrimListenerAttached = true
        }
    } else {
        viewTreeObserver.removeOnPreDrawListener(recomputeScrimListener)
        isRecomputeScrimListenerAttached = false
    }
}

override fun onAttachedToWindow() {
    super.onAttachedToWindow()
    updateListener()
}

override fun onDetachedFromWindow() {
    super.onDetachedFromWindow()
    updateListener() // Bug: isAttachedToWindow is still true here
}
```

It's natural to assume `isAttachedToWindow` is `false` inside [`onDetachedFromWindow()`](https://developer.android.com/reference/android/view/View#onDetachedFromWindow\(\)). In AOSP, however, `View.dispatchDetachedFromWindow()` runs the detach callbacks *before* clearing `mAttachInfo`:

```
dispatchDetachedFromWindow()
  ├── 1. onDetachedFromWindow()           <-- isAttachedToWindow is still true
  ├── 2. onViewDetachedFromWindow()       <-- isAttachedToWindow is still true
  └── 3. mAttachInfo = null;              <-- reset happens here at the end
```

So when `ScrimView.onDetachedFromWindow()` ran:

1. [`isAttachedToWindow`](https://developer.android.com/reference/android/view/View#isAttachedToWindow\(\)) returned `true`.
2. Since `overrideOpacity` was `null`, `if (isAttachedToWindow && overrideOpacity == null)` evaluated to `true`.
3. `updateListener()` entered the registration branch instead of the `else` teardown branch.
4. `isRecomputeScrimListenerAttached` was already `true`, so the call silently did nothing.

### Verifying with PerfettoSQL

Perfetto also exposes the heap graph as SQL tables under **Query (SQL)** in the left sidebar. Querying `heap_graph_reference` confirms all 58 synthetic lambda instances point back to `ScrimView`:

```sql
SELECT
  COALESCE(src_cls.deobfuscated_name, src_cls.name) AS owner_class,
  COALESCE(dst_cls.deobfuscated_name, dst_cls.name) AS referenced_class,
  COUNT(1) AS instance_count
FROM heap_graph_reference r
JOIN heap_graph_object src ON r.owner_id = src.id
JOIN heap_graph_class src_cls ON src.type_id = src_cls.id
JOIN heap_graph_object dst ON r.owned_id = dst.id
JOIN heap_graph_class dst_cls ON dst.type_id = dst_cls.id
WHERE COALESCE(src_cls.deobfuscated_name, src_cls.name) LIKE '%ScrimView%ExternalSyntheticLambda%'
  AND COALESCE(dst_cls.deobfuscated_name, dst_cls.name) LIKE '%ScrimView%'
GROUP BY 1, 2;
```

![Figure 3: Perfetto SQL Query](perfettosql.png)
*Figure 3: Running a custom query on heap_graph_reference in the Perfetto SQL editor verifies that all 58 synthetic lambda instances hold references back to ScrimView.*

### The fix

Unregister unconditionally during detachment instead of routing teardown through attach-state or business-logic checks:

```kotlin
// Fix: unconditionally unregister on window detachment
override fun onDetachedFromWindow() {
    super.onDetachedFromWindow()
    viewTreeObserver.removeOnPreDrawListener(recomputeScrimListener)
    isRecomputeScrimListenerAttached = false
}
```

Property setters can still toggle listener attachment dynamically while the view is attached (such as when `overrideOpacity` changes), but cleanup in `onDetachedFromWindow()` needs to be unconditional.

## Three other ViewTreeObserver traps

While auditing other apps for the same issue, we kept running into three more `ViewTreeObserver` failure modes.

### 1. Removing listeners in `Fragment.onDestroyView()`

A common pattern is trying to clean up listeners during Fragment view teardown:

```kotlin
// Bug: view is already detached in onDestroyView()
override fun onDestroyView() {
    super.onDestroyView()
    // Silently operates on a fresh floating observer, not the window's observer
    binding?.root?.viewTreeObserver?.removeOnGlobalLayoutListener(myListener)
}
```

By the time a Fragment runs [`onDestroyView()`](https://developer.android.com/reference/androidx/fragment/app/Fragment#onDestroyView\(\)), its view hierarchy has already been detached from the window (`mAttachInfo == null`). In AOSP, calling `view.viewTreeObserver` when `mAttachInfo` is `null` does not return the active window observer—it allocates a brand-new, empty `mFloatingTreeObserver`.

Your `removeOnGlobalLayoutListener(...)` call runs against that empty floating observer and silently no-ops, while the live window `ViewTreeObserver` keeps holding your listener and the destroyed Fragment. Contrast that with `onDetachedFromWindow()`, where `mAttachInfo` is still non-null, so `viewTreeObserver` still resolves to the active window observer.

### 2. Passing Kotlin method references directly

In Kotlin, it's easy to assume a method reference behaves like a stable function pointer:

```kotlin
// Registration (Kotlin allocates SAM wrapper #1)
view.viewTreeObserver.addOnGlobalLayoutListener(this::onGlobalLayout)

// Teardown (Bug: Kotlin allocates a different SAM wrapper #2)
view.viewTreeObserver.removeOnGlobalLayoutListener(this::onGlobalLayout)
```

`ViewTreeObserver` stores listeners in a `CopyOnWriteArray<T>` and removes them by reference equality (`===`). Passing `this::onGlobalLayout` triggers Kotlin SAM (Single Abstract Method) conversion, which creates a new wrapper object each time the expression is evaluated. The removal call never matches the registered instance and silently does nothing.

Store the listener in an explicit property (for example, `private val layoutListener = ViewTreeObserver.OnGlobalLayoutListener { ... }`) and pass that exact reference to both `addOn...Listener` and `removeOn...Listener`.

### 3. Self-unregistering inside `OnDrawListener`

Trying to remove a one-shot listener from inside its own callback fails in two ways:

```kotlin
// Bug: throws IllegalStateException in AOSP
val drawListener = object : ViewTreeObserver.OnDrawListener {
    override fun onDraw() {
        view.viewTreeObserver.removeOnDrawListener(this)
        performAction()
    }
}
view.viewTreeObserver.addOnDrawListener(drawListener)
```

First, unlike `removeOnPreDrawListener` (which is allowed during pre-draw dispatch), `removeOnDrawListener` is forbidden while drawing is in flight. `ViewTreeObserver` sets `mInDispatchOnDraw = true` during traversal:

```java
// Inside android.view.ViewTreeObserver (AOSP):
public void removeOnDrawListener(OnDrawListener victim) {
    checkIsAlive();
    if (mOnDrawListeners == null) {
        return;
    }
    if (mInDispatchOnDraw) {
        IllegalStateException ex = new IllegalStateException(
                "Cannot call removeOnDrawListener inside of onDraw");
        if (sIllegalOnDrawModificationIsFatal) {
            throw ex;
        } else {
            Log.e("ViewTreeObserver", ex.getMessage(), ex);
        }
    }
    mOnDrawListeners.remove(victim);
}
```

Second, even with `OnPreDrawListener` where self-removal doesn't throw, self-unregistration assumes the callback will actually run. If the view is removed, set to `View.GONE`, or detached before the next traversal pass, `onPreDraw()` never fires and the listener stays stranded on the window's `ViewTreeObserver`.

## Safer patterns

### Prefer `View.OnLayoutChangeListener` for single views

If you only need layout changes on one view, skip `ViewTreeObserver` and use `View.OnLayoutChangeListener`:

```kotlin
// Scoped to the View instance; never touches the window's ViewTreeObserver
val layoutListener = View.OnLayoutChangeListener { _, left, _, right, _, _, _, _, _ ->
    updateToolbarWidth(right - left)
}
toolbar.addOnLayoutChangeListener(layoutListener)

// Teardown:
toolbar.removeOnLayoutChangeListener(layoutListener)
```

`View.OnLayoutChangeListener` callbacks live inside the view itself (`View.mListenerInfo.mOnLayoutChangeListeners`) rather than on `ViewRootImpl`. Because the callback never escapes to the window root, it shares the view's lifetime—even if teardown is missed, it gets garbage-collected with the view.

### Wrap window-wide observers in `OnAttachStateChangeListener`

Sometimes you genuinely need a window-scoped `ViewTreeObserver`—for example, tracking IME insets, observing scroll offsets across sibling views, or coordinating multi-view layouts. In those cases, bind registration to the host view's attach state:

```kotlin
/**
 * Binds a window-scoped ViewTreeObserver listener to a host View's
 * window attachment lifecycle.
 */
class SafeGlobalLayoutObserver(
    private val hostView: View,
    private val callback: () -> Unit
) : View.OnAttachStateChangeListener {

    // Hold an explicit reference so removal by reference equality (===) succeeds
    private var activeWrapper: ViewTreeObserver.OnGlobalLayoutListener? = null

    fun attach() {
        hostView.addOnAttachStateChangeListener(this)
        if (hostView.isAttachedToWindow) {
            registerOnWindow()
        }
    }

    fun detach() {
        hostView.removeOnAttachStateChangeListener(this)
        unregisterFromWindow()
    }

    override fun onViewAttachedToWindow(v: View) {
        registerOnWindow()
    }

    override fun onViewDetachedFromWindow(v: View) {
        unregisterFromWindow()
    }

    private fun registerOnWindow() {
        if (activeWrapper != null) return
        val wrapper = ViewTreeObserver.OnGlobalLayoutListener {
            Trace.beginSection("global_layout_pass")
            try {
                callback()
            } finally {
                Trace.endSection()
            }
        }
        hostView.viewTreeObserver.addOnGlobalLayoutListener(wrapper)
        activeWrapper = wrapper
    }

    private fun unregisterFromWindow() {
        val wrapper = activeWrapper ?: return
        val vto = hostView.viewTreeObserver
        // Guard against window teardown where ViewTreeObserver is no longer alive
        if (vto.isAlive) {
            vto.removeOnGlobalLayoutListener(wrapper)
        }
        activeWrapper = null
    }
}
```

### Use AndroidX `doOnPreDraw` and `doOnLayout` for one-shot callbacks

For one-shot measurement, layout, or animation work, use the extension functions in `androidx.core:core-ktx` instead of managing `ViewTreeObserver` manually:

```kotlin
import androidx.core.view.doOnPreDraw
import androidx.core.view.doOnLayout

view.doOnPreDraw { v ->
    updateUI(v.width)
}

view.doOnLayout { v ->
    alignFloatingButton(v.top)
}
```

Under the hood, [`doOnPreDraw`](https://developer.android.com/reference/kotlin/androidx/core/view/package-summary#\(android.view.View\).doOnPreDraw\(kotlin.Function1\)) uses AndroidX's [`OneShotPreDrawListener`](https://developer.android.com/reference/androidx/core/view/OneShotPreDrawListener), which implements both `ViewTreeObserver.OnPreDrawListener` and `View.OnAttachStateChangeListener`. If the draw pass runs, it removes itself and invokes your lambda; if the view is detached first, `onViewDetachedFromWindow()` unregisters it before it can be stranded. [`doOnLayout`](https://developer.android.com/reference/kotlin/androidx/core/view/package-summary#\(android.view.View\).doOnLayout\(kotlin.Function1\)) uses a self-removing `View.OnLayoutChangeListener`, scoped directly to the view.

---

If you want to check your own app for window-level retention, capture a snapshot with Perfetto's [Java heap profiler](https://perfetto.dev/docs/data-sources/java-heap-profiler) and inspect `ViewTreeObserver` in Heapdump Explorer. If you run into another interesting leak pattern, share it on [Perfetto GitHub Discussions](https://github.com/google/perfetto/discussions).
