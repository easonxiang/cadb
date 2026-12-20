# AI contribution instructions

Use the project documentation as the source of truth. Before changing code, read the relevant public headers, implementation, tests, and the applicable section of [README.md](README.md) or [language integration guide](examples/languages/README.md). Do not copy their API descriptions or setup steps into this file.

## Change boundaries

- Keep ADB protocol framing, authentication state, stream handling, SYNC, and task behavior in cadb. Do not add a second implementation in an example or platform bridge.
- Keep cadb portable C11 and preserve the public API's documented ownership, timeout, cancellation, partial I/O, and error-code contracts.
- Keep private keys and platform trust policy outside cadb; use the public callback and transport interfaces.
- Treat examples as integration demonstrations. Do not make production behavior depend on example-only code.
- Avoid unrelated edits and generated/build output. Do not change public behavior or compatibility accidentally; call out intentional API or behavior changes in the change summary.

## Verification and delivery

- Add or update focused tests for behavior changes and boundary conditions.
- Run the relevant CMake build and CTest commands documented in README.md. For protocol, memory, or transport changes, use the sanitizer configuration when available.
- Report the commands run and their results. If a check cannot run, state why.
- Keep changes reviewable and focused. Pull request descriptions should summarize behavior, compatibility impact, and verification; wait for required CI checks before merging.

## Dependency use

- Downstream projects must use a reviewed immutable cadb tag or commit, never a floating branch. Follow README.md for integration details.
- Do not change release tags or rewrite shared Git history.
