# Collections

<!-- doctest-flags: --borrow-check=on -->

Lists, maps, sets and arrays of fixed size: what they do, who owns them, and what replaces the literals and operators of other languages.

## Lists: `[T]`

- `[1, 2, 3]`; an empty one needs a type: `var xs: [Int] = []`. `fill(n, 0)` makes `n` copies of a value.
- `xs[i]` reads and writes, checked: an index outside the list stops the program. `xs[a..b]` is a new list. There are no negative indexes.
- Changing a list needs a `var`: `push`, `pop`, `insert(i, v)`, `remove(i)` (gives the element), `clear`, `reverse`, `sort`, `xs[i] = v`.
- `xs.len()`, `xs.contains(v)`. There is no `is_empty`, `first`, `last`, `append`, `extend` or `join` on a list: write `xs.len() == 0`, `xs[0]`, `xs[xs.len() - 1]`, a loop with `push`, `", ".join(xs)`.
- `sort()` orders numbers and strings, ascending. It takes no comparison: to order objects, write the loop (below).
- One owner: `val ys = xs` is `E0328`. Write `xs.copy()` or `xs.take()`.

```iron
func main() {
    var xs = [5, 3, 8]
    xs.push(1)
    xs.insert(0, 9)
    val removed = xs.remove(1)
    xs.sort()
    val last = xs[xs.len() - 1]
    var text: [String] = []
    for x in xs { text.push("{x}") }
    println("{", ".join(text)}; removed {removed}, last {last}, {xs[1..3].len()} in the middle")
}
```

```output
1, 3, 8, 9; removed 5, last 9, 2 in the middle
```

## `map`, `filter`, `reduce`

- `xs.map(f)`, `xs.filter(f)`, `xs.reduce(start, f)`, `xs.forEach(f)`, and `sum()` for numbers. Each gives a new list or value; a chain runs as one loop where that cannot be seen.
- The parameter types of the lambda may be left out. `map` needs its result type: `func(x) -> String { ... }`.
- The lambda needs braces and `return`. It may read lists of the function around it.

```iron
func main() {
    val words = ["fig", "banana", "kiwi"]
    val lengths = words.map(func(w) -> Int { return w.len() })
    val long = words.filter(func(w) { return w.len() > 3 })
    val total = lengths.reduce(0, func(acc, n) { return acc + n })
    println("{long.len()} {total} {lengths.sum()}")
}
```

```output
2 13 13
```

## Ordering objects

```iron
object Player {
    val name: String
    val score: Int
}

func insert_sorted(var out: [Player], p: Player) {
    var at = out.len()
    while at > 0 and out[at - 1].score < p.score { at -= 1 }
    out.insert(at, p)
}

func main() {
    var ranking: [Player] = []
    for p in [Player("Ana", 3), Player("Bo", 7), Player("Cy", 5)] {
        insert_sorted(ranking, p)
    }
    for p in ranking { println("{p.name} {p.score}") }
}
```

```output
Bo 7
Cy 5
Ana 3
```

## Maps: `Map[K, V]`

- `Map[String, Int]()` or `var m: Map[String, Int] = Map()`. There is no literal and no `m[k]`.
- `m.put(k, v)`, `m.has(k)`, `m.remove(k)` (says whether it was there), `m.len()`, `m.clear()`, `m.keys()`, `m.values()`.
- `m.get(k)` stops the program when the key is absent. Use `m.get_or(k, d)`, or `m.find(k)`, a `V?`.
- `get` gives a copy. To change a value, put it back: `m.put(k, m.get_or(k, 0) + 1)`; or keep `shared` objects in the map.
- `for (k, v) in m` visits every entry, in no order. For an order, sort the keys.
- A map of lists: read with `m.get(k)`, and to add to one, take a copy, change it and `put` it back.

```iron
func main() {
    var counts = Map[String, Int]()
    for w in "b a b c b".split(" ") {
        counts.put(w, counts.get_or(w, 0) + 1)
    }
    var keys = counts.keys()
    keys.sort()
    for k in keys { println("{k} {counts.get(k)}") }
    val z = counts.find("z")
    println("{z == null} {counts.has("a")}")
}
```

```output
a 1
b 3
c 1
true true
```

## Sets: `Set[T]`

- `Set[Int]()`; `add(x)` says whether `x` was new; `has`, `remove`, `len`, `values()`, `for x in s`.

```iron
func main() {
    var seen = Set[Int]()
    var unique: [Int] = []
    for x in [3, 1, 3, 2, 1] {
        if seen.add(x) { unique.push(x) }
    }
    println("{unique.len()} {seen.has(2)}")
}
```

```output
3 true
```

## An object as a key

A key type is an integer, `Bool`, `String`, or an object that declares `impl Hashable` with these two methods.

```iron
object Cell impl Hashable {
    val x: Int
    val y: Int
    pure func hash() -> Int { return self.x * 31 + self.y }
    pure func equals(other: Hashable) -> Bool {
        if other is Cell { return self.x == other.x and self.y == other.y }
        return false
    }
}

func main() {
    var visited = Set[Cell]()
    visited.add(Cell(1, 2))
    println("{visited.has(Cell(1, 2))} {visited.has(Cell(2, 1))}")
}
```

```output
true false
```

## Fixed size

- `[T; N]` is an array of exactly `N`, stored in place: `var grid: [Int; 4] = [0, 0, 0, 0]`. Unlike a list it is copied by naming it.
- `[T; <=N]` is a list that holds at most `N`, also in place.
- A tuple cannot be an element of a list (`E0202`): declare a small object.

## The three most common mistakes

Indexing a map: write `m.get(k)`, `m.find(k)` or `m.put(k, v)`.

<!-- doctest-expect-error: E0202 -->
```iron
func main() {
    var m = Map[String, Int]()
    m["a"] = 1
    println("{m.len()}")
}
```

An empty list without a type: `var xs: [Int] = []`.

<!-- doctest-expect-error: E0229 -->
```iron
func main() {
    var xs = []
    xs.push(1)
}
```

A list that a method keeps without a copy: `self.rows.push(row.copy())`.

<!-- doctest-expect-error: E0328 -->
```iron
object Table {
    var rows: [[Int]]
    init() { self.rows = [] }
    func add(row: [Int]) { self.rows.push(row) }
}

func main() {
    var t = Table()
    t.add([1, 2])
    println("{t.rows.len()}")
}
```

## More

[Values and copies](values-and-copies.md) for ownership, [borrow checking](borrow-checking.md) for changes inside a loop. In the [manual](../language_definition.md): 2.3 for lists and arrays, 9.3 for the methods of lists, 9.10 for maps and sets.
