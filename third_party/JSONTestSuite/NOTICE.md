# JSONTestSuite (test data only)

Vendored unmodified from [nst/JSONTestSuite](https://github.com/nst/JSONTestSuite) at commit
`1ef36fa01286573e846ac449e8683f8833c5b26a`, under the included MIT license (Copyright (c) 2016
Nicolas Seriot). Only `test_parsing/` (318 `y_` / `n_` / `i_` cases) and `LICENSE` are kept.

- Use: conformance vectors for `std::json` (tests/test_compiler.py
  `test_json_test_suite_conformance`, J5). Nothing here is compiled or shipped.
- `MANIFEST`: SHA-256 of every file; `LICENSE` SHA-256
  `4b59f90278ae8d3057a0b56b7037a5720a879931495604f03acd1698d3324be4`.
- Bytes are the test (BOMs, invalid UTF-8, CR line ends): `.gitattributes` marks the tree `-text`.
