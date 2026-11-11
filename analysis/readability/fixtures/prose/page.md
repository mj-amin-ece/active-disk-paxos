# A fixture page

A sentence with a dash — the em kind — and one with ` -- ` inside backticks, like `a -- b`.

| column | note |
|---|---|
| `x -- y` | code in a table cell |
| phase 4 | a history reference in a cell |

See `engine.cpp:123` for the line, and `src/runtime/loop.cpp` for the file.

```text
a -- b in a fence is not read, nor is phase 9 here.
```

Prose between two fences is read, as this sentence -- with its dash -- shows.

```sh
just check   # a second fence, phase 3 inside it, not read
```

- a list item with twelve words in it and no stop at the end here
- another item of the same length with twelve words and no stop at its end
- a third item of twelve words that would make the run long if joined

| column | note |
|---|---|
| a first cell with a few words in it and no stop | a second cell with eleven words of its own and no stop |

A link inside parentheses (see [the arena](../internals/memory.md#the-free-list)) is one word, not nested parentheses.

A sentence of about twenty words that ends right here, with enough words in it to pass the twenty mark. `code()` starts the next sentence, which has about fifteen words of its own, no more.

!!! note "History"
    This admonition is read like any paragraph (R179).
