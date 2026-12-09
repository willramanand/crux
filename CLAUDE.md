# Cairn (Clynx compiler + std)

## Changes requested by consumer projects

Do not change the compiler, std or first-party libraries just because one project (ProjectThoth, vortex-crux, veyl,
rhift, a clynx-packages package, ...) asks or would find it convenient. Change them only when the request exposes an
actual gap that would affect any user, or something users of a language / std / library absolutely expect.

- Ask: would any user hit this or expect this? Yes → fix it here, with a test; the commit body states the general
  case, not the project. No → it is the app's job: answer with the pattern to use on existing pieces, or propose the
  general version a library would offer instead.
- Bugs, soundness holes and security issues always count as general.
- std stays building blocks (small, general primitives); opinionated framework / policy code belongs in packages.
