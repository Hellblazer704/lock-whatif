# Security

`lock-whatif record` runs the program you give it with your own rights and loads a library into
it. Do not use it on setuid programs (the loader ignores it there anyway).

A trace holds the program's path, its memory map and code addresses. It holds no program data.
`report` treats a trace as untrusted input, but it also reads the binaries named in the memory
map, so open traces from other people only on a machine where that is acceptable.

Report a vulnerability through GitHub's private vulnerability reporting on this repository.
