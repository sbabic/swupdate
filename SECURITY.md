<!--
SPDX-FileCopyrightText: 2013 Stefano Babic <stefano.babic@swupdate.org>

SPDX-License-Identifier: GPL-2.0-only
-->

# Security Policy

Security is taken very seriously inside SWUpdate. If you think you have found
a security vulnerability, please read the next sections and follow the
instructions to report your finding.

## Supported Versions

Security fixes are made for:

| Version                         | Supported          |
| ------------------------------- | ------------------ |
| master                          | :white_check_mark: |
| latest release (currently 2026.12.y) | :white_check_mark: |
| older releases                  | :x:                |

Users of older releases should update to the latest release.

## Reporting a Vulnerability

Please report vulnerabilities privately, preferably via e-mail to
security@nabladev.com, or as a private report on GitHub
(Security -> Report a vulnerability). Do not report them on the mailing list
or in public issues.

Please provide a detailed description of the issue, the steps to reproduce it,
the affected version(s) and, if already available, a proposal for a fix.

Include as much of the following information as possible to help us better
understand the nature and scope of the potential issue:

  * Type of issue (e.g. buffer overflow, privilege escalation, etc.)
  * Full paths of source file(s) related to the issue
  * The location of the affected source code (tag/branch/commit or direct URL)
  * Any special configuration required to reproduce the issue
  * The distro version affected
  * Step-by-step instructions to reproduce the issue
  * Proof-of-concept or exploit code (if possible)
  * Impact of the issue, including how an attacker might exploit the issue

This information will help us triage your report more quickly.

If for some reason you do not receive a response, please follow up via e-mail
to ensure we received your original message.

## How Reports Are Handled

1. We acknowledge the report within 7 days.
2. We analyze it, reproduce it and tell the reporter whether we consider it a
   vulnerability (see below), together with our reasoning.
3. A vulnerability is fixed privately. The fix is published in a release of
   the supported versions, together with a security advisory. We agree the
   date of the publication with the reporter; our goal is to publish within
   90 days of the report.
4. A report that we do not consider a vulnerability is handled as a bug: it is
   fixed in public, on the mailing list, and the reporter is credited.

## What Is a Vulnerability

SWUpdate installs software as root. Its security model is:

  * The signature of sw-description protects the content of an update. An
    update whose content does not match a valid signature must never be
    installed or activated.
  * Interfaces that face the network, such as the embedded web server, must
    withstand any input from an unauthenticated client.
  * The signer of an update is trusted: sw-description can run scripts and
    handlers as root, so it can do anything on the device.
  * The configured update server (suricatta backend) and anyone who can write
    to the control socket are trusted: they can already start updates and
    change the configuration.
  * TMPDIR and the configuration files are under the control of the
    integrator, who must protect them.

A finding that breaks one of the guarantees above, or that lets an attacker
gain more than the trust model already gives them, is a vulnerability. Other
findings, for example a crash that only a trusted component can trigger, are
handled as bugs.

## CVE Assignment

Every published security advisory gets a CVE ID. The IDs are currently
requested through GitHub, which is a CVE Numbering Authority (CNA), and are
added to the advisory when they are assigned.

If you want a CVE ID for a report, please contact security@nabladev.com and
do not request it from another CNA: we coordinate the ID with the advisory.

## Advisories and Credits

Security advisories are published on GitHub:
https://github.com/sbabic/swupdate/security/advisories

Reporters are credited in the advisory, in the CVE record and in the commit
(Reported-by), unless they prefer to stay anonymous.
