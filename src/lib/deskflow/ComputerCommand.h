/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <QString>

namespace deskflow {

//! Run a user configured command line as a detached process
/*!
The command line is split the way QProcess::splitCommand() does and started
detached; no shell is involved.  Use e.g. "sh -c \\"...\\"" for pipes,
redirections or shell builtins.
Returns false if the command line is empty or the process could not be
started.
*/
bool runComputerCommand(const QString &commandLine);

} // namespace deskflow
