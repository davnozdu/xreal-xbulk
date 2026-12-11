# xreal-xbulk

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Быстрый USB-канал между XREAL One Pro и телефоном в обход сетевого стека.

Очки добавляют к своему USB-гаджету дополнительный интерфейс производителя (класс 0xff) с двумя bulk-каналами. Компьютеры и телефоны без приложения его игнорируют. Интернет и всё остальное продолжают работать по NCM/ECM. Приложение-компаньон XREAL Stream открывает этот интерфейс через Android USB Host API, root не нужен, и гонит по нему TCP-соединения плеера и лаунчера.

## Установка и включение

1. На очках: `xreal-pkg install xbulk` (или установщик с `--with xbulk`). Нужен лаунчер v0.5.1+.
2. На телефоне: с root — модуль [cast_cancel v1.6](https://github.com/davnozdu/cast-cancel)
   (демон, без диалогов); без root — [XREAL Stream 0.5.2](https://github.com/davnozdu/xreal-android-companion).
   Обоим нужен `xbulk-phone` с телефонной стороны туннеля; он лежит в модуле и в приложении,
   а этот релиз содержит его же отдельным файлом вместе с `usbevent` (см. ниже).
3. В настройках очков: «USB Tunnel» — видео и управление XREAL Stream по туннелю;
   «Internet via Tunnel» — весь интернет очков (TCP, DNS, UDP, NTP) через телефон, раздача не нужна.
   Оба пункта по умолчанию выключены.

Маршрут в туннель (`0/1` + `128/1` на `xtun0`, DNS `127.0.0.1`) включается не по настройке,
а по факту: xbulkd создаёт `/tmp/xbulk.inet`, только когда пир в HELLO сказал, что везёт
интернет (бит 2, или вместе биты DNS и UDP). Пир без этого — старый модуль, тестовый хост —
оставляет USB-сеть как есть, без чёрной дыры; `xbulk-tun.sh watch` снимает маршруты и гасит
hev, как только сессия кончилась. Если туннель пропал, работает прежняя сеть через USB;
в крайнем случае хватает перезагрузки очков.

Что покрыто: TCP динамических программ (libxtun), TCP ядра и статических программ (hev:
SOCKS5 CONNECT + UDP ASSOCIATE), UDP динамических программ (T_UDPOPEN/T_UDP), DNS.
SOCKS5 UDP ASSOCIATE добавлен в xbulkd; hev уже был настроен на `udp: 'udp'`.

DNS: пока сессии нет, в resolv.conf остаются серверы USB-сети и добавляется
`options timeout:1 attempts:1` — мёртвый DNS из DHCP телефона больше не вешает запрос
на 30 с (busybox — 3 с, один getaddrinfo — один таймаут). Когда сессия умеет DNS, первой
идёт строка `nameserver 127.0.0.1 # xbulk`, а options убираются.

**ssh очков через туннель** (демон модуля): `adb forward tcp:2222 tcp:8022`, затем
`ssh -p 2222 root@127.0.0.1`. Раздача, telnet и сеть через USB не нужны.

Журналы: на очках `/tmp/xbulk.log` (RAM), на телефоне `/data/adb/xbulk-phone.log`
(подключения и ошибки, до 256 КБ). Подробный журнал — только с `-v`.

**Телефонная сторона не опрашивает шину.** `xbulk-phone` в простое спит в `recv` на
`NETLINK_KOBJECT_UEVENT`: подключение очков и включение у них «USB Tunnel» перечисляют USB
заново, поэтому событие приходит от ядра; проверка раз в 30 с осталась только на случай
пропущенного события (≈1 с ЦП в сутки). Рядом лежит `usbevent` — тот же приём для модуля
cast_cancel: он печатает `usb add` / `usb remove` / `usb ifadd` / `drm change` и им же
пользуется демон диалога, чтобы в простое не тратить ничего. Для очков он не нужен.

## Замеры (USB 2.0, Mac как хост)

| Путь | Скорость | CPU очков | Прерываний в секунду |
|---|---|---|---|
| xbulk, 4 × 256 КБ | 40,6 МБ/с на очки, 40,1 МБ/с с очков | 8% / 6% (простой 5%) | 160 / 140 |
| NCM + TCP | 30,7 / 33,8 МБ/с | 38% / 55% | 3 900 / 7 300 |

Время «вопрос — ответ» для 64 байт: 0,13 мс по xbulk, 1,16 мс по сети. Подробности в [RESULTS.md](RESULTS.md).

## Состав

- `xbulkd.c`, `tunnel.c`: демон на очках (FunctionFS и асинхронный ввод-вывод Linux). По умолчанию работает туннелем, протокол описан в [PROTOCOL.md](PROTOCOL.md). Режимы `-b` (замер) и `-e` (эхо) служат для тестов.
- `xbulk-up.sh` и `xbulk-down.sh` добавляют интерфейс в работающий гаджет и убирают его. Изменения живут только в памяти, при сбое скрипт возвращает стандартный гаджет, перезагрузка тоже. FunctionFS монтируется с `no_disconnect=1`: падение демона не отключает остальной USB (сеть). `xbulk-watch.sh` перезапускает канал, не больше 3 раз за 10 минут.
- `xbulk-host.py`: «телефонная» сторона туннеля для тестов с компьютера.
- `xbulk-bench.py`: замер скорости и задержки с компьютера (pyusb).

## Сборка

GitHub Actions собирает статический `xbulkd` под aarch64 (артефакт `xbulkd`). Локально:

```sh
aarch64-linux-gnu-gcc -O2 -Wall -static -pthread -o xbulkd xbulkd.c
```

## Поддержать проект

Проект делается в свободное время и бесплатно. Если он сэкономил вам время — можно отблагодарить:

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Спонсорство по желанию: код и релизы остаются открытыми для всех.
