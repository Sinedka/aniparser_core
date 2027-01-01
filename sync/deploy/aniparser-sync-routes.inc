    ssl_protocols TLSv1.2 TLSv1.3;
    access_log off;
    limit_req_status 429;
    client_max_body_size 3m;
    proxy_set_header Host $http_host;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_set_header X-Forwarded-Proto https;
    proxy_set_header X-Forwarded-For $remote_addr;
    proxy_set_header X-HTTP-Method-Override "";
    add_header Cache-Control "no-store";
    location = /api/health { proxy_pass http://127.0.0.1:18091/api/health; }
    location /shared/ { root /var/www/aniparser-web; }
    location = /list/ { rewrite ^ /list.html last; }
    location = /list.html { internal; root /opt/aniparser-sync; default_type text/html; add_header Referrer-Policy no-referrer; add_header Cache-Control no-store; }
    location = /oauth/callback { alias /opt/aniparser-sync/oauth.html; default_type text/html; add_header Referrer-Policy no-referrer; add_header Cache-Control no-store; }
    location = /_/ { rewrite ^ /confirm.html last; }
    location = /confirm.html { internal; root /opt/aniparser-sync; }
    location ~ ^/api/collections/users/(records|auth-with-password|auth-with-oauth2|request-password-reset|request-verification|confirm-password-reset|confirm-verification)$ {
        if ($request_method != POST) { return 405; }
        limit_req zone=ani_auth burst=12 nodelay;
        client_max_body_size 8k;
        proxy_pass http://127.0.0.1:18091$uri;
    }
    location = /api/ani/delete-account {
        if ($request_method != POST) { return 405; }
        limit_req zone=ani_auth burst=5 nodelay;
        client_max_body_size 8k;
        proxy_pass http://127.0.0.1:18091/api/ani/delete-account;
    }
    location ~ ^/api/ani/(v1|v2|mail|providers|profile|friends|lists)$ {
        if ($request_method != POST) { return 405; }
        limit_req zone=ani_api burst=64 nodelay;
        proxy_pass http://127.0.0.1:18091$uri;
    }
    location / { return 404; }
