# Third-party software

CocoServe bundles the following dependencies to keep artifact builds stable:

- GoogleTest, under the BSD 3-Clause License. See
  `third_party/googletest/LICENSE`.
- HiGHS and OpenBLAS static libraries and headers. HiGHS is distributed under
  the MIT License; its license and attribution files are under
  `third_party/highs/share/doc/HIGHS/`. OpenBLAS is distributed under the BSD
  3-Clause License.
- Protocol Buffers C++ sources generated at build time from
  `proto/message.proto`. The generated code therefore matches the system
  Protocol Buffers library supplied by the host or selected base image.

The bundled HiGHS/OpenBLAS binaries target x86-64 Linux. Reviewers using
another architecture must replace the bundle with an equivalent native HiGHS
installation.
