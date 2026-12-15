---
hidden: true
title: Diagnosing a 1 GB ViewTreeObserver Memory Leak with Perfetto
author: @goldenluk
summary: How a scrim view leaked almost 1 GB of dead UI in a production app, and how we tracked it down with Perfetto.
cover: cover.png
---

A scrim is the semi-transparent overlay that dims the screen behind a drawer or dialog. In one production Android app, a scrim view was holding on to almost 1 GB of memory. Every time the user opened and closed the overlay, another dead view hierarchy stayed alive, and by the time we looked there were 58 of them.

The cause was a [ViewTreeObserver](https://developer.android.com/reference/kotlin/android/view/ViewTreeObserver) listener that was never removed. We've seen this kind of leak many times across large Android apps. It usually comes down to details of the View lifecycle that you can't see from the public API.

## Why ViewTreeObserver outlives your View

A `ViewTreeObserver` doesn't belong to the view you get it from. Once a view is attached, it returns the observer shared by every view in the window. So a listener registered from a [Fragment](https://developer.android.com/reference/androidx/fragment/app/Fragment) is really registered on the window. If that listener references the Fragment or any of its views, and nobody removes it, the window keeps the Fragment and its whole view hierarchy alive for as long as the window exists.

![Figure 1: Retention path diagram](path.png)
*Figure 1: How the window's ViewTreeObserver keeps a destroyed Fragment and its views alive.*

## Finding the leak in Perfetto

Our telemetry showed this app's memory growing over time, so we took a [Java heap dump](https://perfetto.dev/docs/data-sources/java-heap-profiler) and opened it in Perfetto.

### The flamegraph

In **Memory Explorer**, the **Top Down** view of the **Flamegraph** tab made the problem obvious:

![Figure 2: Perfetto Heap Profile Flamegraph](flamegraph.png)
*Figure 2: Almost the whole heap sits under ScrimView's listener lambda.*

Normally memory is spread across lots of features. Here almost all of it hung off one column under the window: `View$AttachInfo` -> `ViewTreeObserver` -> `ViewTreeObserver$CopyOnWriteArray` -> `...` -> `ScrimView$$ExternalSyntheticLambda0 [58 instances]` -> `ScrimView [58 instances]`.

The listener was the method reference `this::recomputeScrim`, and like any Kotlin lambda it captures `this`, which here is the `ScrimView`. Each time the overlay closed without the listener being removed, `mOnPreDrawListeners` kept one more dead `ScrimView`. Through its parents, each of those kept a destroyed Fragment, its `ViewModel` and all its views alive. Most of the memory was in the [`Bitmap`](https://developer.android.com/reference/android/graphics/Bitmap)s those dead hierarchies still pointed to.

### Why `onDetachedFromWindow()` didn't unregister it

The author of `ScrimView.kt` did try to remove the listener on detach:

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

The catch is that [`isAttachedToWindow`](https://developer.android.com/reference/android/view/View#isAttachedToWindow\(\)) is still `true` inside [`onDetachedFromWindow()`](https://developer.android.com/reference/android/view/View#onDetachedFromWindow\(\)). `View.dispatchDetachedFromWindow()` calls the detach callbacks first and only clears `mAttachInfo` at the end:

```
dispatchDetachedFromWindow()
  ├── 1. onDetachedFromWindow()           <-- isAttachedToWindow is still true
  ├── 2. onViewDetachedFromWindow()       <-- isAttachedToWindow is still true
  └── 3. mAttachInfo = null;              <-- reset happens here at the end
```

So when `onDetachedFromWindow()` called `updateListener()`, the view still looked attached and `overrideOpacity` was `null`, and the code took the registration branch. The listener was already registered, so that did nothing, and the `else` branch that removes it never ran.

### Verifying with PerfettoSQL

We wanted to double check this with SQL. The heap graph is also available as tables in the **Query (SQL)** page, and this query counts the references from the lambda to `ScrimView`:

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
*Figure 3: All 58 lambda instances point back to a ScrimView.*

### The fix

The fix is to always remove the listener on detach, instead of going through the same checks used to add it:

```kotlin
// Fix: unconditionally unregister on window detachment
override fun onDetachedFromWindow() {
    super.onDetachedFromWindow()
    viewTreeObserver.removeOnPreDrawListener(recomputeScrimListener)
    isRecomputeScrimListenerAttached = false
}
```

The property setters can still add and remove the listener while the view is attached, for example when `overrideOpacity` changes. It's only the cleanup on detach that has to be unconditional.

## Three other ViewTreeObserver traps

While checking other apps for the same bug, we kept finding three other ways these listeners leak.

### 1. Removing listeners in `Fragment.onDestroyView()`

A common place to remove listeners is `onDestroyView()`:

```kotlin
// Bug: view is already detached in onDestroyView()
override fun onDestroyView() {
    super.onDestroyView()
    // This is a new, empty observer, not the window's one
    binding?.root?.viewTreeObserver?.removeOnGlobalLayoutListener(myListener)
}
```

By the time [`onDestroyView()`](https://developer.android.com/reference/androidx/fragment/app/Fragment#onDestroyView\(\)) runs, the views have already been detached from the window and `mAttachInfo` is `null`. In that state `view.viewTreeObserver` doesn't return the window's observer. It creates a new, empty one.

The remove call goes to that empty observer and does nothing, while the window's observer still holds the listener and, through it, the destroyed Fragment. In `onDetachedFromWindow()`, `mAttachInfo` is still set, so you get the real observer.

### 2. Passing Kotlin method references directly

It's easy to assume a Kotlin method reference gives you the same object every time:

```kotlin
// Registration (Kotlin allocates SAM wrapper #1)
view.viewTreeObserver.addOnGlobalLayoutListener(this::onGlobalLayout)

// Teardown (Bug: Kotlin allocates a different SAM wrapper #2)
view.viewTreeObserver.removeOnGlobalLayoutListener(this::onGlobalLayout)
```

It doesn't. Passing `this::onGlobalLayout` where a Java interface is expected goes through SAM conversion, which creates a new wrapper object every time. `ViewTreeObserver` removes listeners by identity, so the remove never matches what was added.

Keep the listener in a property, like `private val layoutListener = ViewTreeObserver.OnGlobalLayoutListener { ... }`, and pass that same object to both calls.

### 3. Self-unregistering inside `OnDrawListener`

A one-shot listener that removes itself from its own callback has two problems:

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

First, you can't call `removeOnDrawListener` while a draw is being dispatched. `ViewTreeObserver` checks for exactly this:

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

`removeOnPreDrawListener` doesn't have this restriction, but that leads to the second problem: removing yourself only works if your callback runs. If the view is removed, set to `View.GONE` or detached before the next traversal, `onPreDraw()` never fires and the listener stays on the window's observer.

## Safer patterns

### Prefer `View.OnLayoutChangeListener` for single views

If you only care about one view's layout, use `View.OnLayoutChangeListener` instead of `ViewTreeObserver`:

```kotlin
// Scoped to the View instance; never touches the window's ViewTreeObserver
val layoutListener = View.OnLayoutChangeListener { _, left, _, right, _, _, _, _, _ ->
    updateToolbarWidth(right - left)
}
toolbar.addOnLayoutChangeListener(layoutListener)

// Teardown:
toolbar.removeOnLayoutChangeListener(layoutListener)
```

These listeners are stored on the view itself, not on the window, so they can't outlive it. If you forget to remove one, it's collected along with the view.

### Wrap window-wide observers in `OnAttachStateChangeListener`

Sometimes you do need a window-level listener, for example to track IME insets or to coordinate layout across several views. In that case, tie the listener to the host view's attach state:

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

For one-shot work, use `doOnPreDraw` and `doOnLayout` from `androidx.core:core-ktx` rather than managing the listener yourself:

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

[`doOnPreDraw`](https://developer.android.com/reference/kotlin/androidx/core/view/package-summary#\(android.view.View\).doOnPreDraw\(kotlin.Function1\)) uses [`OneShotPreDrawListener`](https://developer.android.com/reference/androidx/core/view/OneShotPreDrawListener), which listens for both the pre-draw and the view being detached, and removes itself on whichever comes first. [`doOnLayout`](https://developer.android.com/reference/kotlin/androidx/core/view/package-summary#\(android.view.View\).doOnLayout\(kotlin.Function1\)) uses a `View.OnLayoutChangeListener`, which lives on the view anyway.

---

To check your own app, take a heap dump with Perfetto's [Java heap profiler](https://perfetto.dev/docs/data-sources/java-heap-profiler) and look for `ViewTreeObserver` in Memory Explorer. If you find another interesting leak, tell us about it on [GitHub Discussions](https://github.com/google/perfetto/discussions).
