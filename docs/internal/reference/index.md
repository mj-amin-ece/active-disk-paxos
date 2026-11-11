# Reference

!!! info "Source of truth"
    The pages this section lists, each with its own source-of-truth block.

Look-up material that does not belong in the prose chapters:

- [Tests](tests.md): the three test binaries, where a test goes, and every
  test file with what it covers.
- [Support matrix](support-matrix.md): which actions each backend supports,
  and the roadmap.
- [Glossary](glossary.md): short definitions of the recurring terms, each
  with a link to its page.
- [Record lines](records.md): every `PREFIX key=value` line the programs
  print, with its keys in order. The parsers live in `cloudlab/tools/records/`.
- [Result files](results.md): the JSON file a benchmark run writes, its
  schema, and `results summarize`.
- [Algorithms](algorithms.md): the pseudocode and the papers under `algos/`,
  each mapped to the commpass primitives and to its example.
- [Further reading](resources.md): papers and external resources on RDMA,
  XDP and user-space schedulers.

Two generated look-up pages live in other sections:
[Presets](../getting-started/presets.md), every cluster shape under
`cloudlab/presets/`, and the [Exception map](../internals/exceptions.md),
every `throw` of the library.
