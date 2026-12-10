# xmip-core-contract-java

An example, and no part of Xmip: a content contract written in Java, behind a
C shim that a node opens as a shared library through the module boundary,
`include/xmip_module.h` in
[xmip-core-abi](https://github.com/xmip-io/xmip-core-abi) (architecture
decision record ADR-0012). It is Apache-2.0, so a module made from it stays
its author's (ADR-0023, amendment 2026-11-28).

**It embeds a Java virtual machine (JVM) in the process that loads it.** The
shim starts a JVM inside the host through the Java Native Interface (JNI)
and forwards every call of the contract table to Java. JNI stays because
the Foreign Function and Memory API (JEP 454) can neither create a JVM nor
export an entrypoint. ADR-0018, amendment 2026-10-05, keeps a JVM out of
Xmip's own processes unless configuration invites it, so this shows a module
of one's own, never one of Xmip's. The owner mounted it as an example on
2026-11-28: *Mount them all*.

## What it shows

- `java/xmip/contract/Contract.java`: the contract itself, `validate` judging
  a whole Stream against the bound descriptor and `implies` answering what
  the descriptor determines.
- `shim/xmip_java_shim.c`: the entrypoint, the contract table and the
  lifecycle as the C example in `example/contract-c_cpp` has them, in C23.
  The JVM's library is opened at `start`, never linked, from
  `XMIP_JVM_LIBRARY` or under `JAVA_HOME`, with the class path
  `XMIP_JAVA_CLASSPATH`; one JVM per process being JNI's rule, a second
  module instance attaches to the first's. The contract class and its two
  methods are found once at `start`; a call finds nothing again.
- `tests/ContractTest.java`: plain Java checks with no framework, the Java
  Development Kit (JDK) the only thing they need.

## Where it stands

Mounted at `example/contract-java` (ADR-0016, amendment 2026-11-28). It needs
JDK 27 (its `jni.h` names `JNI_VERSION_24`, the version the shim asks for)
and a C23 compiler, with `module/foundation/abi/include` and the JDK's
`jni.h` on the include path; nothing in the estate builds, tests or loads it
yet (open problem 236).
