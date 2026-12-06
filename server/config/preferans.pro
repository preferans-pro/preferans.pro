# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2025 Oleksandr Kozlov

# For example:
#
# https://certbot.eff.org/instructions?ws=nginx&os=pip
#
# sudo rm /etc/nginx/sites-enabled/default
# sudo touch /etc/nginx/sites-available/preferans.pro
# sudo ln -s /etc/nginx/sites-available/preferans.pro /etc/nginx/sites-enabled/
# sudo nginx -t
# sudo chmod o+x $HOME/Work/workspace/preferans
# sudo nginx

# The headers and the error pages say "nginx", not its version and the system: nothing to look known bugs up by
server_tokens off;

# The logins of Prefadmin, at most 10 a minute per address: Prefadmin limits the failed ones too
limit_req_zone $binary_remote_addr zone=prefadmin_login:10m rate=10r/m;

server {
    listen 80;
    listen [::]:80;
    server_name preferans.pro www.preferans.pro;

    return 301 https://preferans.pro$request_uri;
}

server {
    listen 80;
    listen [::]:80;
    server_name oleksandrkozlov.com www.oleksandrkozlov.com;

    location = / {
        return 301 https://preferans.pro;
    }

    location = /preferans {
        return 301 https://preferans.pro;
    }

    location = /preferans/ {
        return 301 https://preferans.pro;
    }

    location = /prefbuff {
        return 301 https://preferans.pro/prefbuff;
    }

    location = /prefbuff/ {
        return 301 https://preferans.pro/prefbuff;
    }

    location = /prefadmin {
        return 301 https://preferans.pro/prefadmin/;
    }

    location / {
        return 404;
    }
}

server {
    listen 443 ssl;
    listen [::]:443 ssl;
    server_name preferans.pro;

    ssl_certificate /etc/letsencrypt/live/preferans.pro/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/preferans.pro/privkey.pem;
    include /etc/letsencrypt/options-ssl-nginx.conf;
    ssl_dhparam /etc/letsencrypt/ssl-dhparams.pem;

    location = /prefbuff {
        return 301 /prefbuff/;
    }

    # The statistics of the players who are signed in: nothing for a search engine, which sees only an empty page
    location /prefbuff/ {
        add_header X-Robots-Tag "noindex, nofollow" always;
        proxy_pass http://127.0.0.1:8081/;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    # Prefadmin, the admin web tool (tools/prefadmin), on the loopback: its own login, sessions and headers
    location = /prefadmin {
        return 301 /prefadmin/;
    }

    location = /prefadmin/api/login {
        limit_req zone=prefadmin_login burst=5 nodelay;
        proxy_pass http://127.0.0.1:9091/api/login;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    location /prefadmin/ {
        proxy_pass http://127.0.0.1:9091/;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        client_max_body_size 64k;
    }

    location = /prefbuff/favicon.ico {
        alias /home/olkozlo/Work/workspace/preferans/tools/prefbuff/cards/favicon.ico;
        log_not_found off;
        access_log off;
    }

    location /assets/cards/ {
        proxy_pass http://127.0.0.1:8081;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    location = /favicon.ico {
        alias /home/olkozlo/Work/workspace/preferans/build-client/bin/favicon.ico;
        log_not_found off;
        access_log off;
    }

    # The Ukrainian pages were under /uk/ (the language code) first; /ua/ is what people read as Ukrainian
    location = /uk/pravyla/ {
        return 301 /ua/rules/;
    }

    location ^~ /uk/ {
        rewrite ^/uk/(.*)$ /ua/$1 permanent;
    }

    location = /og-uk.png {
        return 301 /og-ua.png;
    }

    # The Russian rules were /pravila/ first, then /rules/, now /ru/rules/ as the other languages have them
    location ^~ /pravila/ {
        return 301 /ru/rules/;
    }

    location = /rules/ {
        return 301 /ru/rules/;
    }

    # The game and the pages around it (client/web: the rules, the landing pages, robots.txt, sitemap.xml). A path that
    # isn't there is a 404, not the game: search engines count a page that answers everything as a duplicate.
    location / {
        alias /home/olkozlo/Work/workspace/preferans/build-client/bin/;
        index index.html;
        try_files $uri $uri/ =404;
        # The names of the files stay the same from build to build: the browser asks whether they have changed (ETag)
        # rather than guess, so a new index.js never meets an old index.wasm
        add_header Cache-Control "no-cache" always;
    }

    error_page 404 /404.html;
    # The pages are UTF-8: said in the header too, so that no crawler guesses the encoding of the Cyrillic text
    charset utf-8;
    charset_types text/plain text/css application/javascript text/javascript application/xml text/xml;

    # The game is big (index.wasm, index.data); compressed, it loads faster, which search engines count too
    gzip on;
    gzip_comp_level 5;
    gzip_min_length 1024;
    gzip_vary on;
    gzip_types text/css application/javascript application/json application/xml text/xml image/svg+xml
               application/wasm application/octet-stream;
}

server {
    listen 443 ssl;
    listen [::]:443 ssl;
    server_name www.preferans.pro;

    ssl_certificate /etc/letsencrypt/live/preferans.pro/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/preferans.pro/privkey.pem;
    include /etc/letsencrypt/options-ssl-nginx.conf;
    ssl_dhparam /etc/letsencrypt/ssl-dhparams.pem;

    return 301 https://preferans.pro$request_uri;
}

server {
    listen 443 ssl;
    listen [::]:443 ssl;
    server_name oleksandrkozlov.com www.oleksandrkozlov.com;

    ssl_certificate /etc/letsencrypt/live/oleksandrkozlov.com/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/oleksandrkozlov.com/privkey.pem;
    include /etc/letsencrypt/options-ssl-nginx.conf;
    ssl_dhparam /etc/letsencrypt/ssl-dhparams.pem;

    location = / {
        return 301 https://preferans.pro;
    }

    location = /preferans {
        return 301 https://preferans.pro;
    }

    location = /preferans/ {
        return 301 https://preferans.pro;
    }

    location = /prefbuff {
        return 301 https://preferans.pro/prefbuff;
    }

    location = /prefbuff/ {
        return 301 https://preferans.pro/prefbuff;
    }

    location = /prefadmin {
        return 301 https://preferans.pro/prefadmin/;
    }

    location / {
        return 301 https://preferans.pro$request_uri;
    }
}
