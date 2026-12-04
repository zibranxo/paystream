SHELL := powershell.exe
.SHELLFLAGS := -NoProfile -Command

.PHONY: pg-start pg-stop pg-reset up down test test-int smoke seed bench

pg-start:
	./scripts/pg-local.ps1 -Action start

pg-stop:
	./scripts/pg-local.ps1 -Action stop

pg-reset:
	./scripts/pg-local.ps1 -Action reset

up:
	./scripts/start-stack.ps1

down:
	./scripts/stop-stack.ps1

smoke:
	./scripts/smoke-test.ps1

test:
	./core/gradlew.bat -p core test
	cd simulator; npm test
	cd gateway; npm test
	cd dashboard; npm test

test-int:
	./core/gradlew.bat -p core test --tests "*Integration*"

seed:
	& "C:\Program Files\PostgreSQL\17\bin\psql.exe" -h 127.0.0.1 -p 5432 -U paystream -d paystream -f loadtest/seed.sql

bench:
	node loadtest/node/bench_runner.mjs
