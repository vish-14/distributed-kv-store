# Practice branch

Two parts are empty here: `RespParser::next` in `src/resp.cpp`, and `LruList` in
`src/lru.h`. Write them, then run:

```
cmake -S . -B build -DSANITIZE=ON && cmake --build build -j
./build/unit_tests --gtest_filter='LruList*'
./build/unit_tests --gtest_filter='RespParser*'
```

Start with `LruList`; it is shorter. When both pass, run all tests with
`ctest --test-dir build -j4`: the server depends on both parts.

Then compare with `git diff main -- src/lru.h src/resp.cpp`.
