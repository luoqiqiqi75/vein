# Third-party notices

The MIT license at the repository root covers Vein's own code. Bundled source retains its original copyright and license notices.

| Component | License or notice in this tree |
| --- | --- |
| libhv | [BSD-3-Clause](cpp/deps/libhv/LICENSE) and source headers (includes bundled wepoll under BSD-2-Clause and http_parser under MIT) |
| spdlog | [MIT](cpp/deps/spdlog/LICENSE) and source headers |
| fmt | [License](cpp/deps/spdlog/include/spdlog/fmt/bundled/fmt.license.rst) and source headers |
| msgpack-c | [COPYING](cpp/deps/msgpack-c/COPYING), [NOTICE](cpp/deps/msgpack-c/NOTICE) and [Boost terms](cpp/deps/msgpack-c/LICENSE_1_0.txt) |
| pugixml | [MIT](cpp/deps/pugixml/LICENSE.md) |
| simdjson | Apache-2.0 / MIT ([LICENSE](cpp/deps/simdjson/LICENSE) and [LICENSE-MIT](cpp/deps/simdjson/LICENSE-MIT)) |
| Godot-derived hash functions and ordered map | MIT notices in [hashfuncs.h](cpp/include/ve/core/impl/hashfuncs.h), [hashfuncs.cpp](cpp/src/core/hashfuncs.cpp) and [ordered_hashmap.h](cpp/include/ve/core/impl/ordered_hashmap.h) |

System OpenSSL is optional and is supplied by the build environment.
