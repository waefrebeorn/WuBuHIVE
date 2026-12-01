# WuBuHIVE starter

A copy-me skeleton: `main.c` uses the hive, the frame, and `clear_with` the way a real system does.

```sh
cp -r templates/starter ~/myproject
cd ~/myproject
make && ./starter
```

If your project lives somewhere other than inside this repo, point `HIVE` at the library root:

```sh
make HIVE=/path/to/WuBuHIVE
```

## What to change

- `entity` in `main.c` is the element type — replace it with yours.
- `entity_dtor` frees whatever your element owns; if it owns nothing, pass `NULL` to `clear_with`.
- Block capacity (8 here) is the granularity of growth: memory is allocated in whole blocks and never returned
  until `clear`. Pick something that makes the peak-live working set a small number of blocks.
- Add your own invariant checks next to `wb_hive_validate`, and call them in tests after adversarial sequences.

## The three habits this template encodes

1. **Write every field after `emit`.** Slots are recycled; contents are undefined, not zero.
2. **Use `drop_at` when sweeping**, `drop` when you hold a pointer and nothing else.
3. **`clear_with` for owned memory.** `clear` frees blocks only — it is not a destructor.
