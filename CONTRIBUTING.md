# Contributing

## Issues, discussions and pull requests

Every issue, discussion and pull request is read; an automated review reads each pull
request first. A mention of the maintainer does not move anything ahead, and replies come
in batches, not as notifications arrive; asking again, in the same thread or another, does
not either. Mention the maintainer when it is needed: a disagreement, a decision that is
theirs to make, or work in several issues or pull requests to coordinate. Say what is
needed in that comment. Otherwise, what helps is what the forms ask for: the logs for a
bug, and for a pull request what you ran and what you saw.

## Android settings and translations

For a new setting, a change to user-facing text or a translation-only pull request,
see [Settings and translations](docs/settings-and-translations.md). Run
`python3 scripts/check-translations.py` from the repository root to check the resources.
To see what's missing in a language, add e.g. `--missing values-es`.

## License

iDroid is under the GNU GPL, version 3 or later ([LICENSE](LICENSE)). What you contribute
is under the license of the file it goes into, the GPL unless the file says otherwise:
you keep your copyright, and the project and everyone else receive your work under that
license. Each source file says its license on its first line (or the line after `#!`):

```
// SPDX-License-Identifier: GPL-3.0-or-later
```

A new file carries that line. The exceptions are the files that are part of other
projects' work, under those projects' licenses:

| Path | License |
| --- | --- |
| `gpu/patches/`, `gpu/bundle/compat/` | changes to reims-vgpu and metal2vulkan, and what their build uses: `GPL-2.0-or-later OR LGPL-3.0-or-later`, as theirs |
| `tools/fwprep/aea/` | MIT, its authors' ([its LICENSE](tools/fwprep/aea/LICENSE)) |

## Sign-off (Developer Certificate of Origin)

Every commit carries a `Signed-off-by:` line with a name and an address you can be reached
at. The name may be your real name or a pseudonym you use consistently, such as your
GitHub username; the address may be your GitHub noreply address
(`<id>+<username>@users.noreply.github.com`, shown under Settings → Emails). No anonymous
sign-offs. The line says that you certify the Developer Certificate of Origin below for
that commit: that you may contribute it under the project's license. `git commit -s`
adds the line:

```
Signed-off-by: Your Name <you@example.com>
```

A pull request whose commits are not all signed off cannot be merged. To sign off the
commits of a branch afterwards: `git rebase --signoff main`.

```
Developer Certificate of Origin
Version 1.1

Copyright (C) 2004, 2006 The Linux Foundation and its contributors.

Everyone is permitted to copy and distribute verbatim copies of this
license document, but changing it is not allowed.


Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I
    have the right to submit it under the open source license
    indicated in the file; or

(b) The contribution is based upon previous work that, to the best
    of my knowledge, is covered under an appropriate open source
    license and I have the right under that license to submit that
    work with modifications, whether created in whole or in part
    by me, under the same open source license (unless I am
    permitted to submit under a different license), as indicated
    in the file; or

(c) The contribution was provided directly to me by some other
    person who certified (a), (b) or (c) and I have not modified
    it.

(d) I understand and agree that this project and the contribution
    are public and that a record of the contribution (including all
    personal information I submit with it, including my sign-off) is
    maintained indefinitely and may be redistributed consistent with
    this project or the open source license(s) involved.
```

## Nothing of Apple's

iDroid contains no Apple software, and it stays that way. Do not commit:

- any part of a firmware: binaries, libraries, the shared cache, frameworks' resources,
  plists, images, the device tree, or anything extracted, decrypted or disassembled from
  them, whole or in part;
- code copied from Apple's open sources (XNU, dyld, libdispatch, CF, …). They are under
  the APSL, which does not mix with the GPL. Read them to learn how the system behaves,
  then write the behaviour in your own code. Names, numbers and record layouts that a
  program needs to speak to the system (system call numbers, MIG routine numbers, a
  structure's fields) are interfaces, not code; `kernel/gen/` holds such tables, made by
  `tools/gen_*_names.py`, and a file that declares such things says where they come from;
- Apple's or anyone's keys, certificates, or anything that gets around a protection
  (an App Store app's encryption, activation);
- code under a license the GPL, version 3, does not allow to be combined with it.

Code from another project under a license that allows it (MIT, BSD, Apache-2.0, LGPL,
GPL) keeps its copyright notice and license, and the commit says where it came from.
