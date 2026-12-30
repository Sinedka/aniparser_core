# Эксплуатация aniparser-sync

Основной API работает на https://sync.aniparser.site через nginx на 443.
Старые версии используют https://164.92.150.21:9443. Оба адреса ведут на
127.0.0.1:18091 с общим набором маршрутов и лимитами. Сайт по умолчанию
на 443 и сервис на 8443 остаются за CORE. Для проверки используйте
/api/health. Корень сайта возвращает 404.

## Сертификат и nginx

1. Проверьте A-запись sync.aniparser.site и доступность TCP 80 и 443.
   Создайте /var/www/aniparser-sync/.well-known/acme-challenge с правами
   0755. Установите aniparser-acme.conf в /etc/nginx/conf.d и примените
   через `nginx -t && systemctl reload nginx`.
2. Выпустите сертификат командой
   `/opt/core-certbot/bin/certbot certonly --webroot -w /var/www/aniparser-sync --cert-name aniparser-sync -d sync.aniparser.site`.
3. Установите aniparser-sync-routes.inc в /etc/nginx/snippets и
   aniparser-sync.conf в /etc/nginx/conf.d. На этом VPS для старого IP
   используется сертификат core-mobile с отдельным core-mobile-renew.timer.
   Проверьте nginx и примените конфигурацию без остановки.
4. Установите aniparser-sync-renew.service и aniparser-sync-renew.timer
   в /etc/systemd/system. Выполните `systemctl daemon-reload`,
   `systemctl enable --now aniparser-sync-renew.timer` и
   `/opt/core-certbot/bin/certbot renew --cert-name aniparser-sync --dry-run`.
   Таймер проверяет сертификат дважды в сутки. После продления nginx
   перечитывает конфигурацию. Проверяйте срок действия снаружи на обоих адресах.

## Проверка и обновление

1. Проверьте `free -m`, `df -h /`, `ss -ltn`, `nginx -t`, состояние
   core, core-server-control, nginx и aniparser-sync. Проверьте доступность
   /api/health по HTTPS. Зафиксируйте состояние до изменений.
2. Запустите `systemctl start aniparser-sync-backup`. Проверьте новую копию
   и свободное место. Сохраните текущий бинарник, unit-файлы и конфигурацию
   nginx в закрытом каталоге root. При первой установке сохраните архив
   /etc/nginx и убедитесь, что все новые пути и порты свободны.
3. Собирайте на рабочей машине из каталога sync с Go 1.27.3.
   Выполните `go mod verify`, `go test ./...` и
   `CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags="-s -w" -o ../out/server .`.
   Проверьте [интеграцию](../../docs/SYNC.md) в одноразовом окружении.
   Передавайте бинарник по SSH. Сверяйте SHA-256 до установки.
4. Для новой установки создайте системную группу и пользователя aniparser-sync
   без shell с домашним каталогом /var/lib/aniparser-sync. Установите
   /opt/aniparser-sync/server (root, 0755), backup.py, oauth.html и confirm.html (root,
   0644). Создайте /var/backups/aniparser-sync (root, 0700). Установите файлы
   .service и .timer в /etc/systemd/system, выполните `systemctl daemon-reload`
   и `systemctl enable --now aniparser-sync aniparser-sync-backup.timer`.
   При обновлении замените бинарник через переименование промежуточного
   файла и перезапустите только aniparser-sync. Миграции выполняются автоматически.
5. Проверьте `curl -fsS http://127.0.0.1:18091/api/health`. До открытия порта
   создайте первую копию БД. Установите конфигурацию из этого каталога, проверьте
   `nginx -t` и только при успехе выполните `systemctl reload nginx`.
   При ошибке проверки верните сохранённый конфиг. Повторите проверки сервисов.
6. Проверьте `curl -fsS https://sync.aniparser.site/api/health`, старый адрес на 9443 и страницу
   /_/. Внешний доступ к панели и API администраторов закрыт. В nginx
   установлены лимиты на IP, для аккаунтов 12 запросов в минуту с кратким
   всплеском до 12, для обмена 6 в секунду с запасом на пакетную миграцию.
   PocketBase дополнительно ограничивает вход. Проверяйте ответы 429.

## Авторизация и SMTP

Панель доступна только через SSH-туннель
`ssh -N -L 18093:127.0.0.1:18091 <администратор>@164.92.150.21`
по адресу http://127.0.0.1:18093/_/. Создайте первого администратора штатной
командой PocketBase superuser в закрытой сессии на VPS, от имени aniparser-sync
с --dir=/var/lib/aniparser-sync. Не сохраняйте администраторские данные в
репозитории, shell history, логах или приложении. Вывод запуска отключён,
чтобы приглашение первичной настройки не попало в журнал.

В панели задайте параметры SMTP, адрес отправителя и App URL
https://sync.aniparser.site. Проверьте доставку тестового письма, подтверждение
почты и сброс пароля. До включения SMTP Core сообщает о недоступности почты.
Публичный маршрут /_/ отдаёт только confirm.html. Токен во фрагменте ссылки
не отправляется в access log. При смене адреса обновите App URL, nginx,
сертификат и адрес в AccountManager, затем пересоберите клиентов.

## Копии, восстановление и наблюдение

Таймер запускается в 04:15 UTC с разбросом до 15 минут. backup.py использует
SQLite Online Backup, проверяет целостность и хранит последние 14 снимков
основной data.db. Это локальные копии с конфиденциальными данными. Для
защиты от потери VPS настройте отдельное шифрованное хранилище. Журнал
auxiliary.db, медиа и внешние файлы в снимок не входят.

Для проверки восстановления скопируйте выбранный снимок в новый изолированный
каталог под именем data.db, выполните PRAGMA integrity_check и запустите
совместимую версию на свободном loopback-порту. Не запускайте тестовые
операции над рабочей базой. При откате со сменой схемы остановите только
aniparser-sync, сохраните текущий каталог целиком вместе с WAL, восстановите
проверенную копию в отдельный каталог с владельцем aniparser-sync и режимом
0700. Переключайтесь после согласования потери изменений после даты копии.
Если курсор клиентов опережает восстановленную БД, до открытия доступа
нужна сверка библиотек и повторная инициализация курсоров.

Контролируйте `systemctl show aniparser-sync -p MemoryCurrent -p NRestarts`,
`journalctl -u aniparser-sync -u aniparser-sync-backup` и рост entries,
receipts и devices. Сервис ограничен 288 МиБ памяти и 70% одного CPU.

## Настройка Google, GitHub и почты через systemd

1. Подготовьте DNS и сертификат для отдельного имени сервиса. Сохраните
   работающий адрес API для старых клиентов. На новом HTTPS-адресе откройте
   те же разрешённые пути nginx, включая /oauth/callback, /_/ и обработчики
   подтверждения. Не записывайте параметры callback в журналы прокси.
2. Создайте OAuth Web client в Google и при необходимости OAuth App в GitHub.
   Укажите точный адрес возврата `https://sync.aniparser.site/oauth/callback` с портом,
   если он нестандартный. Google не принимает публичный IP вместо домена.
3. Подготовьте /etc/aniparser-sync/providers.json (root, 0600, каталог 0700)
   по образцу providers.example.json. Задайте origin без завершающего слеша.
   В oauth оставьте только настроенные провайдеры. Для почты укажите sender,
   SMTP-хост, порт, TLS и отдельный пароль. Сохраните origin https://sync.aniparser.site
   и при настройке только почты. Не передавайте секреты через аргументы команд.
4. Установите providers.conf в /etc/systemd/system/aniparser-sync.service.d/.
   Выполните `systemctl daemon-reload` и `systemctl restart aniparser-sync`.
   Пропущенные секции сохраняют настройки PocketBase. Для отключения OAuth
   задайте пустой массив oauth, для SMTP выставьте smtp.enabled в false.
   БД и резервные копии содержат конфиденциальную конфигурацию.
5. Проверьте POST /api/ani/providers с JSON {}. Проверьте реальную доставку,
   переход по ссылкам и возврат из браузера с тестовым аккаунтом Android.
   Смена origin для callback не требует смены адреса API клиента, пока старый
   адрес продолжает обслуживаться.
