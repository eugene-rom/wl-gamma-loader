# wl-gamma-loader

[English](README.md) | **Русский**

Лёгкий Wayland-демон на C++20 для загрузки калибровочных кривых (`vcgt`) из `.icc`-профилей в аппаратные гамма-таблицы мониторов через протокол `wlr-gamma-control-unstable-v1` (работает в `labwc`, `sway`, `river`, `wayfire` и других wlroots-композиторах).

## Возможности
- Чтение табличных (8/16-бит) и формульных тегов `vcgt` из `.icc` без внешних библиотек (нужен только `libwayland-client`).
- Линейная интерполяция под аппаратный размер гамма-таблицы каждого монитора (`gamma_size`).
- Назначение отдельных профилей каждому выходу (`DP-1`, `eDP-1`, ...) или `*` по умолчанию.
- Поддержка hotplug (подключение/отключение мониторов на лету).
- Автоматическое повторное применение гаммы после пробуждения из `suspend`/`hibernate` через подписку на `logind` (`PrepareForSleep`, опционально через `libsystemd`; отключается флагом `--no-sleep-watch`).
- Перезагрузка конфига и профилей без перезапуска по `SIGHUP` (`killall -HUP wl-gamma-loader`).
- Автоматический возврат штатной гаммы при завершении по `SIGINT`/`SIGTERM`.

## Сборка и установка
Зависимости: `g++`, `gcc`, `make`, `pkg-config`, `libwayland-dev` (`wayland-client` + `wayland-scanner`), опционально `libsystemd-dev` (для автоматического восстановления гаммы после сна/гибернации).

```bash
make                 # WITH_SYSTEMD=auto (подхватит libsystemd, если установлен)
make WITH_SYSTEMD=0  # сборка без зависимости от libsystemd
make install         # ставит в ~/.local/bin/wl-gamma-loader
```

## Использование

Посмотреть подключённые мониторы и размер их аппаратной гамма-таблицы:
```bash
wl-gamma-loader --list
```

Запуск через аргументы командной строки:
```bash
wl-gamma-loader DP-1="~/.local/share/icc/monitor.icc" eDP-1="~/.local/share/icc/laptop.icc"
```

Запуск через конфиг (по умолчанию `~/.config/wl-gamma-loader.conf`, если аргументы не переданы):
```ini
# Формат: ИМЯ_ВЫХОДА = ПУТЬ_К_ICC (или linear для сброса)
DP-1  = ~/.local/share/icc/monitor.icc
eDP-1 = ~/.local/share/icc/laptop.icc
```

```bash
wl-gamma-loader
wl-gamma-loader -c /path/to/custom.conf
```

Автозапуск в `~/.config/labwc/autostart` с журналированием в системный лог:
```sh
systemd-cat -t wl-gamma-loader --stderr-priority=warning wl-gamma-loader &
```

> **Примечание:** по спецификации `wlr-gamma-control-unstable-v1` аппаратная гамма-таблица действует, пока процесс `wl-gamma-loader` запущен. Одновременно с ним на том же мониторе нельзя использовать `wlsunset` / `gammastep`.

## Использование ИИ
Этот проект написан с помощью ИИ, протестирован и используется на реальном оборудовании.
