// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once
#include <QString>

class QWidget;

namespace DesktopStyle {
void install();
void refresh();
bool light();
bool reducedMotion();
QString theme();
QString page();
void primary(QWidget* control);
void name(QWidget* control, const QString& label);
}
