// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <QIcon>
#include <QMessageBox>
#include <QtConcurrent/QtConcurrentRun>
#include "citra_qt/configuration/configure_network.h"
#include "citra_qt/uisettings.h"
#include "ui_configure_network.h"

ConfigureWeb::ConfigureWeb(QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureWeb>()) {
    ui->setupUi(this);

#ifndef ENABLE_DISCORD_RPC
    ui->discord_group->setEnabled(false);
#endif
#ifndef ENABLE_WEB_SERVICE
    ui->web_api_url_lineedit->setEnabled(false);
    ui->token_lineedit->setEnabled(false);
#endif
    SetConfiguration();
}

ConfigureWeb::~ConfigureWeb() = default;

void ConfigureWeb::SetConfiguration() {

    ui->web_api_url_lineedit->setText(
        QString::fromStdString(Settings::values.web_api_url.GetValue()));
    ui->token_lineedit->setText(QString::fromStdString(Settings::values.network_token.GetValue()));

#ifdef ENABLE_DISCORD_RPC
    ui->toggle_discordrpc->setChecked(UISettings::values.enable_discord_presence.GetValue());
    ui->toggle_discord_game->setChecked(UISettings::values.discord_show_game.GetValue());
    ui->toggle_discord_time->setChecked(UISettings::values.discord_show_time.GetValue());
    ui->toggle_discord_hide_idle->setChecked(UISettings::values.discord_hide_idle.GetValue());
    // (0 cover, 1 icon, 2 logo)
    ui->discord_picture_combobox->setCurrentIndex(
        !UISettings::values.discord_show_cover.GetValue()  ? 2
        : UISettings::values.discord_game_icon.GetValue() ? 1
                                                           : 0);
    ui->toggle_discord_only_game->setChecked(UISettings::values.discord_only_game.GetValue());
    const auto sync = [this] {
        const bool on = ui->toggle_discordrpc->isChecked();
        ui->toggle_discord_game->setEnabled(on);
        ui->toggle_discord_time->setEnabled(on);
        ui->toggle_discord_hide_idle->setEnabled(on);
        ui->discord_picture_label->setEnabled(on && ui->toggle_discord_game->isChecked());
        ui->discord_picture_combobox->setEnabled(on && ui->toggle_discord_game->isChecked());
        ui->toggle_discord_only_game->setEnabled(on && ui->toggle_discord_game->isChecked());
    };
    connect(ui->toggle_discordrpc, &QCheckBox::toggled, this, sync);
    connect(ui->toggle_discord_game, &QCheckBox::toggled, this, sync);
    sync();
#endif
}

void ConfigureWeb::ApplyConfiguration() {
#ifdef ENABLE_DISCORD_RPC
    UISettings::values.enable_discord_presence = ui->toggle_discordrpc->isChecked();
    UISettings::values.discord_show_game = ui->toggle_discord_game->isChecked();
    UISettings::values.discord_show_time = ui->toggle_discord_time->isChecked();
    UISettings::values.discord_hide_idle = ui->toggle_discord_hide_idle->isChecked();
    UISettings::values.discord_show_cover = ui->discord_picture_combobox->currentIndex() != 2;
    if (ui->discord_picture_combobox->currentIndex() != 2) {
        UISettings::values.discord_game_icon = ui->discord_picture_combobox->currentIndex() == 1;
    }
    UISettings::values.discord_only_game = ui->toggle_discord_only_game->isChecked();
#endif

    Settings::values.web_api_url = ui->web_api_url_lineedit->text().toStdString();
    Settings::values.network_token = ui->token_lineedit->text().toStdString();
}

void ConfigureWeb::RetranslateUI() {
    ui->retranslateUi(this);
}
