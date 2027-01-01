## [Unreleased]

## [9.13.1-beta] - 2027-01-01

### Changed

- Faster field access and method calls
- Faster creation of small array literals
- Writing to io::stdout or io::stderr no longer stops at the first NUL byte, NUL bytes are printed as spaces

### Fixed

- Compile errors and warnings printing an extra blank line after the source line for scripts with CRLF line endings
- std::input and the REPL no longer split long input lines

## [9.13.0-beta] - 2026-12-12

### Changed

- Removed the '--' option from the CLI and the "multiple script files specified" error, arguments after the script path are never treated as options or scripts, so everything after the script path is passed as-is to the script arguments (i.e. os::args)
- Objects are now written @{ field := value; }, '@{ }' is the empty object
- '..(a, b) { .field = value; }' is now '@{ ..a; ..b; field := value; }'
- Attributes are now written as plain names after the variable instead of with '@' (x const := 1;)
- Maps are now written ["key": value], [:] is the empty map
- string->sub renamed to string->slice
- io::exists moved to os::exists
- Duplicate fields in an object literal now raise an "already defined" error

### Fixed

- Callback arity mismatch errors not saying "at least" for variadic callbacks
- Scripts containing a NUL byte being silently cut off at it (reading them now fails)
- Stale --help message

## [9.12.0-beta] - 2026-11-29

### Changed

- Assigning to a field an object doesn't have now raises an error, new fields can only be added with '..'
- string->compare renamed to string->less
- Objects are now written .{ .field = value; }
- 'new' is now .. and a list of objects must be parenthesized: ..(a, b) { .field = value; }
- 'new' and 'object' are no longer keywords

## [9.11.1-beta] - 2026-11-24

### Fixed

- os::system returning the same value for a process killed by a signal as for one that exited with that code
- std::real handling leading spaces differently per base
- Out of memory or runtime errors leaking C resources (handles, buffers, etc.)

## [9.11.0-beta] - 2026-11-19

### Added

- wi_def_builtin, WI_BUILTIN_X (API)
- WI_DEPRECATED (API)

### Changed

- Calling a function that takes self with one argument too few now hints at '->'
- Using '.' on a string, array or map now hints at '->'

### Deprecated

- wi_def_std and wi_def_stm (API), use wi_def_builtin

### Fixed

- import on Windows looking for init.wi with a forward slash (e.g. .\file/init.wi)
- Ctrl+C in the REPL exiting instead of stopping the running input
- io::flush not raising an error when called on files opened for reading only

## [9.10.0-beta] - 2026-11-08

### Added

- std::VERSION
- os::NAME
- io::writefile, io::readfile, io::writefilebytes, io::readfilebytes

### Changed

- Updated disassembly printing format (such as constant indexes now being "[XXXXX]")
- std::puts now outputs a blank newline instead of nothing if no arguments are provided

### Fixed

- import leaking its list of failed attempts when the function it was in ran out of constants
- array->where, array->find and map->where reading freed memory when the callback overwrote the item it was called with and the GC was triggered

## [9.9.1-beta] - 2026-10-30

### Changed

- Globals/locals now report one single unified "variable x is used but not initialized"
- Assigning to a function's own name inside its body now assigns the variable like anywhere else (was a compile error)

### Fixed

- math::log with base 2 or 10 returning slightly inexact results (e.g. math::log(1000, 10) was 2.9999999999999996)
- Invalid escape sequences with a non-ASCII character reporting a broken character in the error message
- Errors raised by a foreign library's wi_module_init leaving the globals of the failed compilation defined
- Reassigning a foreign variable (e.g. std) pointing at the name instead of the =
- << and >> reporting the wrong operand when neither has an integer representation
- os::system running the command before the script's own buffered output
- Assigning to an existing map key or array index while iterating (e.g. inside ->each) raising "modified during iteration"
- Empty string interpolation ("${ }") reporting a confusing "expected string" error at the end of the line

## [9.9.0-beta] - 2026-10-22

### Added

- WI_FFI_STACK_MIN (API)
- WI_NORETURN (API)
- WI_RUN_OOM (API)
- wi_state_reserve_stack (API)
- wi_state_pcall/wi_pcall_fn (API)

### Changed

- wi_push_module now takes an explicit module path (foreign libraries must be rebuilt)
- wi_check_version now takes the minor version and a name too, WI_CHECK_VERSION is updated (foreign libraries must be rebuilt)
- wi_load, wi_def_std, wi_def_stm now return wi_run_result (foreign libraries and embedders must be updated)
- Paths passed to wi_state_run, wi_load and wi_push_module are now copied, they no longer need to outlive the state
- "too many constants" compile error calling functions "prototypes" (technically correct but confusing and can be mistaken for prototype as in prototype-based OOP)
- Callback arity mismatches (e.g. array->each with a function of the wrong arity) now report the arity mismatch more clearly
- Foreign functions can now push up to WI_FFI_STACK_MIN values without triggering a stack overflow error
- wi_state_error and wi_state_abort are now marked noreturn in wi.h
- Calling a method via -> on a value that has no methods now reports "cannot use operator '->' on a value of type X" like the other operators
- import expression now looks for scripts and foreign libraries in lib/wi next to the bin directory instead of lib next to the executable

### Fixed

- wi_load reporting a stale EOF error from a previous compile
- Old generation accumulating under heavy allocation pressure
- Lexer errors in the first token not being reported
- "expected X" errors after a string pointing at its closing quote
- if without else emitting an unnecessary jump opcode
- io::close, io::flush, io::write, io::read, io::writebytes, io::readbytes, and io::seek not reporting what actually caused the failure
- Windows mangling non-ASCII paths, environment variables and command-line arguments
- Out of memory being indistinguishable from a regular runtime error (now returns WI_RUN_OOM)
- Failed compilations leaving their globals defined (e.g. a multi-line REPL input reporting "already defined")
- Scripts starting with a UTF-8 BOM failing to compile
- Local variable limit being 254 instead of the 255 reported in the error
- Out of memory leaking internal buffers (call frames, GC stacks, compiler locals and upvalues, function expression compilers)
- Stack overflow leaking the directory handle of os::listdir
- WI_DEF_FOREIGN_ALL, WI_OBJECT_SET_FOREIGN_ALL and WI_MODULE_EXPORT_FOREIGN_ALL breaking when their arguments used i or entry (because they are all macros)
- Stack overflow errors leaking buffers and file handles in foreign functions
- std::input and the REPL not showing the prompt before reading on some platforms
- Ctrl+C ending a script with exit status 0 (now 130)
- A backslash at the end of a line in a string literal reporting a corrupted error on the wrong line (now "unfinished string")
- std::try failing with a stack overflow when called with 255 arguments
- Error carets being misaligned on lines indented with tabs
- Assigning to a function's own name inside its body silently overwriting the running function (now a compile error)
- Failed compilations leaving values pushed by a foreign library on the stack (e.g. wi_check_version after wi_push_module)
