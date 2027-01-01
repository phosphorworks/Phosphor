// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDir>
#include <QFile>
#include <QString>

/// Writes the list of the keyboard data, as xkeyboard-config has it, into @p folder. The test does not depend on the
/// data of the system.
inline bool writeKeyboardData(const QString& folder)
{
    QFile file(folder + QStringLiteral("/rules/evdev.xml"));
    if (!QDir().mkpath(folder + QStringLiteral("/rules")) || !file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write(R"xml(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE xkbConfigRegistry SYSTEM "xkb.dtd">
<xkbConfigRegistry version="1.1">
  <modelList>
    <model><configItem><name>pc105</name><description>Generic 105-key PC</description><vendor>Generic</vendor></configItem></model>
    <model><configItem><name>thinkpad</name><description>ThinkPad</description></configItem></model>
  </modelList>
  <layoutList>
    <layout>
      <configItem><name>us</name><shortDescription>en</shortDescription><description>English (US)</description>
        <languageList><iso639Id>eng</iso639Id></languageList></configItem>
      <variantList>
        <variant><configItem><name>dvorak</name><description>English (Dvorak)</description></configItem></variant>
      </variantList>
    </layout>
    <layout>
      <configItem><name>de</name><description>German</description></configItem>
      <variantList>
        <variant><configItem><name>nodeadkeys</name><description>German (no dead keys)</description></configItem></variant>
      </variantList>
    </layout>
    <layout><configItem><name>fr</name><description>French</description></configItem></layout>
    <layout><configItem><name>gb</name><description>English (UK)</description></configItem></layout>
  </layoutList>
  <optionList>
    <group allowMultipleSelection="true">
      <configItem><name>grp</name><description>Switching to another layout</description></configItem>
      <option><configItem><name>grp:alt_shift_toggle</name><description>Alt+Shift</description></configItem></option>
      <option><configItem><name>grp:shifts_toggle</name><description>Both Shifts together</description></configItem></option>
    </group>
    <group allowMultipleSelection="false">
      <configItem><name>caps</name><description>Caps Lock behavior</description></configItem>
      <option><configItem><name>caps:escape</name><description>Make Caps Lock an additional Esc</description></configItem></option>
      <option><configItem><name>caps:escape_shifted_capslock</name><description>Make Caps Lock an additional Esc, but Shift + Caps Lock is the regular Caps Lock</description></configItem></option>
      <option><configItem><name>caps:none</name><description>Caps Lock is disabled</description></configItem></option>
    </group>
    <group allowMultipleSelection="true">
      <configItem><name>compose</name><description>Position of Compose key</description></configItem>
      <option><configItem><name>compose:ralt</name><description>Right Alt</description></configItem></option>
      <option><configItem><name>compose:lwin</name><description>Left Win</description></configItem></option>
    </group>
  </optionList>
</xkbConfigRegistry>
)xml") > 0;
}
