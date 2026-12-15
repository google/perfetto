---
hidden: true
title: Hunting Duplicate Strings in Android Heap Dumps
author: @goldenluk
summary: A heap dump with 61,752 strings turned out to hold about 48,000 copies of just four values. This post shows how to find that kind of duplication with Memory Explorer and PerfettoSQL, and how to fix it at the parser.
cover: cover.png
---

`java.lang.String` is near the top of most Android heap dumps, and it's normally written off as the cost of handling text. Often a good share of it is **the same few values, copied thousands of times** by code that parses data from the network or disk. Those copies are easy to miss: heap viewers list strings one instance at a time, so thousands of copies of one value show up as thousands of separate rows.

To show how to find and fix this, we built a small app with a 100-row hourly weather forecast, parsed from JSON into a data class and reloaded every so often.

This post shows how to find those copies in Perfetto's **Memory Explorer**, trace what's holding them with its **Shortest Path from GC Root** view, measure their full cost with **PerfettoSQL**, and stop the parser from making them in the first place.

## Getting a heap dump

There are two main ways to capture the ART/Java heap on Android:

1. **`am dumpheap`**, which writes a full `.hprof` heap dump.
2. **Perfetto's Java heap profiler** (see [Analyzing the Java Heap](https://perfetto.dev/docs/case-studies/memory#java-hprof)).

`am dumpheap` is slower and more expensive, but it captures the entire heap, including the contents of every field, such as string values and primitive arrays. Perfetto's heap profiler is faster and more lightweight, but it records only the shape of the heap graph: object sizes and retaining references, not the contents of the objects.

Perfetto can open both. Finding duplicate strings means comparing their values, so we need `am dumpheap`. All you need is a debuggable build. From the command line, dump the heap and then pull the file:

```
adb shell am dumpheap <package-name> /data/local/tmp/dump.hprof
adb pull /data/local/tmp/dump.hprof
```

A heap dump exported from your IDE's memory profiler works too.

Then open the [Perfetto UI](https://ui.perfetto.dev/) and drag the file in.

## Finding the duplicates

Once the dump is loaded, click **Memory Explorer** in the sidebar. Its **Overview** tab groups duplicate strings by value:

![Memory Explorer's Overview tab groups duplicate strings by value](figure3.png)

*Figure 1: Memory Explorer's Overview tab groups duplicate strings by value.*

Four values have about 12,000 copies each: `"Europe/Bucharest"`, `"Sectorul 2, București"`, `"Partly Cloudy"` and `"București"`. That's about 48,000 of the 61,752 strings in the heap. Below them are the hourly timestamps, with 120 copies each. Every copy is a separate allocation.

## Finding what holds them

To see why the copies are there, click the `12000` link in the **Copies** column, then click any instance. Its **Shortest Path from GC Root** shows the chain of references that keeps it alive:

![The shortest path from a GC root to one copy of "Partly Cloudy"](figure5.png)

*Figure 2: The path to one copy of `"Partly Cloudy"` runs through `ForecastViewModel.forecastHistory` down to `HourlyForecast.condition`.*

So the copies belong to the `HourlyForecast` objects that the ViewModel keeps in its history.

## Going further with PerfettoSQL

The Overview shows which values are duplicated, but two things are harder to see there. Its **Total** column counts only the `String` objects, at 16 bytes each, and the characters are listed separately under **Duplicate Primitive Arrays**. That table labels each group with a content hash, so you can't tell which string an array belongs to. Perfetto exposes the heap dump as SQL tables, so a query in the **Query (SQL)** tab can join each string to its characters.

### Grouping by value

This uses three tables:

* `heap_graph_object`: every object on the heap, with its size.
* `heap_graph_class`: each object's class name, which we use to keep only strings.
* `heap_graph_object_data`: the decoded contents, including the text of every `java.lang.String`.

Joining them lets us `GROUP BY` the string's value, which is what the Overview does:

```sql
SELECT od.value_string AS value, COUNT(*) AS instances
FROM heap_graph_object o
JOIN heap_graph_class c ON o.type_id = c.id
JOIN heap_graph_object_data od ON od.id = o.object_data_id
WHERE c.name = 'java.lang.String'
  AND o.reachable = 1
  AND od.value_string IS NOT NULL
GROUP BY od.value_string
HAVING instances > 1
ORDER BY instances DESC
LIMIT 20;
```

Filtering on `reachable` means we only count strings that the app is still holding alive. The top of the result is the same four values:

![The same four values, counted with SQL](figure1.png)

*Figure 3: The same four values, counted with SQL.*

### What the duplication costs

The Overview's Total column counts only the `String` objects, at 16 bytes each. A heap dump stores each string's characters in a separate `byte[]` or `char[]`, so they aren't included.

NOTE: The separate array only exists in the heap dump. On the device, ART stores the characters inside the `String` object itself. The HPROF format can't describe objects of varying size, so ART writes the characters out as a separate array when it dumps the heap.

To get the full cost, follow each `String` to its array:

```sql
SELECT
  od.value_string AS value,
  COUNT(*) AS instances,
  SUM(o.self_size) AS string_bytes,
  SUM(arr.self_size) AS char_bytes,
  SUM(o.self_size + arr.self_size) AS total_bytes
FROM heap_graph_object o
JOIN heap_graph_class c ON o.type_id = c.id
JOIN heap_graph_object_data od ON od.id = o.object_data_id
JOIN heap_graph_reference r ON r.reference_set_id = o.reference_set_id
JOIN heap_graph_object arr ON arr.id = r.owned_id
JOIN heap_graph_class ac ON arr.type_id = ac.id
WHERE c.name = 'java.lang.String'
  AND od.value_string IS NOT NULL
  AND ac.name IN ('byte[]', 'char[]')
  AND o.reachable = 1
GROUP BY od.value_string
ORDER BY instances DESC
LIMIT 20;
```

![The same grouping, extended to follow each String to its character array](figure2.png)

*Figure 4: The same grouping, extended to follow each String to its character array.*

Including the characters, the four values cost 2.3 MiB, about three times what the `String` objects alone suggest.

## Why strings multiply

Why does every forecast have its own copy of "Partly Cloudy"? Here is the model and the payload:

```kotlin
@Serializable
data class HourlyForecast(
    val time: String,
    val timezone: String,
    val location: String,
    val city: String,
    val condition: String,
    val temp: Double
)
```

```json
[
  {
    "time": "2026-03-01T00:00:00Z",
    "timezone": "Europe/Bucharest",
    "location": "Sectorul 2, București",
    "city": "București",
    "condition": "Partly Cloudy",
    "temp": 15.0
  }
]
```

A string literal in Kotlin code is stored once, and everything that uses it shares the same object. Strings read from JSON aren't shared. Each time the parser reads "Partly Cloudy", it creates a new `String`, with no memory of the last one. That's true of kotlinx.serialization, Moshi, Gson and Jackson.

The ViewModel keeps 12,000 forecasts in its history, and each has the same four values, so 48,000 strings hold just four values between them. The hourly timestamps add another 12,000: 100 distinct times, reloaded 120 times.

Real apps hit the same pattern whenever many cached objects repeat a few values, such as currency codes, order states or timezones.

## Fixing it

The goal is for all 12,000 forecasts to share one `String` per value, without touching the UI or the ViewModel. There are two ways to do it, depending on whether you control the parser.

### Option 1: Deduplicate while parsing

With kotlinx.serialization, you can deduplicate inside the decoder, so each forecast is built with a shared string from the start:

```kotlin
import androidx.collection.LruCache
import kotlinx.serialization.KSerializer
import kotlinx.serialization.Serializable
import kotlinx.serialization.builtins.serializer
import kotlinx.serialization.encoding.Decoder

object PooledStringSerializer : KSerializer<String> by String.serializer() {
    private val pool = LruCache<String, String>(256)

    override fun deserialize(decoder: Decoder): String {
        val value = decoder.decodeString()
        return synchronized(pool) {
           pool[value] ?: value.also { pool.put(it, it) }
        }
    }
}

// Shorthand on Kotlin 1.8.20+ (or annotate properties directly with @Serializable(with = ...)):
typealias PooledString = @Serializable(with = PooledStringSerializer::class) String
```

Then use `PooledString` for the repeated fields:

```kotlin
@Serializable
data class HourlyForecast(
    val time: PooledString,
    val timezone: PooledString,
    val location: PooledString,
    val city: PooledString,
    val condition: PooledString,
    val temp: Double
)
```

`PooledString` is still a plain `String`, so nothing else in the app changes.

TIP: Size the cache to the number of distinct values you expect. 256 is plenty here: four repeated values plus 100 timestamps.

### Option 2: Deduplicate after loading

If you can't change the parser, for example because the models come from a third-party SDK, run the parsed list through a small pool right after loading:

```kotlin
class StringPool(maxSize: Int = 256) {
    private val cache = LruCache<String, String>(maxSize)

    fun intern(value: String): String = synchronized(cache) {
       cache[value] ?: value.also { cache.put(it, it) }
    }
}

fun HourlyForecast.deduplicated(pool: StringPool) = copy(
    time = pool.intern(time),
    timezone = pool.intern(timezone),
    location = pool.intern(location),
    city = pool.intern(city),
    condition = pool.intern(condition)
)

// Reused in your repository/data source across loads:
private val stringPool = StringPool()

// Applied when loading from disk/network:
val forecasts = rawForecasts.map { it.deduplicated(stringPool) }
```

This briefly makes a second copy of each forecast, which the GC collects soon after.

NOTE: `String.intern()` also works, but every call takes a process-wide lock, which adds up when you intern tens of thousands of fields.

### Checking the fix

Take a new heap dump after the change and open the **Overview** tab again. The weather and timestamp strings are gone:

![Memory Explorer's Overview tab after deduplicating](figure6.png)

*Figure 5: After the fix, only a few small framework strings are left in Duplicate Strings.*

To check that all the forecasts are still there and now share one string per value, run:

```sql
SELECT
  od.value_string AS value,
  COUNT(DISTINCT o.id) AS string_instances,
  COUNT(r.id) AS forecast_references
FROM heap_graph_object o
JOIN heap_graph_object_data od ON od.id = o.object_data_id
JOIN heap_graph_reference r ON r.owned_id = o.id
WHERE o.reachable = 1
  AND r.field_name GLOB '*HourlyForecast*'
  AND od.value_string IN (
    'Europe/Bucharest',
    'Sectorul 2, București',
    'Partly Cloudy',
    'București'
  )
GROUP BY od.value_string;
```

![Every row now reports 1 string instance and 12,000 forecast references](figure7.png)

*Figure 6: Each value now has one `String`, shared by 12,000 forecasts.*

## When not to deduplicate

* **Unique values.** Pooling UUIDs, precise timestamps or URLs saves nothing and costs a lookup per row. The timestamps here are rounded to the hour, which is why they repeat.
* **Caches that never evict.** A static map that only grows is a leak. Use a bounded `LruCache`, or a map that only lives for one parse.
* **Short-lived data.** If a response is parsed and thrown away soon after, the GC cleans up the duplicates for you. Focus on strings that stay reachable.

---

Next time `String` is near the top of a heap dump, open it in [ui.perfetto.dev](https://ui.perfetto.dev/) and check the **Overview** tab in **Memory Explorer**. To see the full cost of each value, use [PerfettoSQL](https://perfetto.dev/docs/analysis/perfetto-sql-getting-started). You can also point a coding agent at the dump with the [Perfetto AI Skill](https://perfetto.dev/docs/getting-started/using-ai). If you find an interesting case of duplication in your own app, share it on [GitHub Discussions](https://github.com/google/perfetto/discussions).
