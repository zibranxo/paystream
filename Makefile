SHELL := powershell.exe
.SHELLFLAGS := -NoProfile -Command

.PHONY: pg-start pg-stop pg-reset core-build up down test test-int smoke seed bench

pg-start:
	./scripts/pg-local.ps1 -Action start

pg-stop:
	./scripts/pg-local.ps1 -Action stop

pg-reset:
	./scripts/pg-local.ps1 -Action reset

core-build:
	cmake -S core -B core/build -G "MSYS Makefiles" -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe" -DCMAKE_BUILD_TYPE=Release
	cmake --build core/build -j

up:
	./scripts/start-stack.ps1

down:
	./scripts/stop-stack.ps1

smoke:
	./scripts/smoke-test.ps1

test: core-build
	ctest --test-dir core/build --output-on-failure
	cd simulator; npm test
	cd gateway; npm test
	cd dashboard; npm test

test-int: core-build
	ctest --test-dir core/build -R integration --output-on-failure

seed:
	& "C:\Program Files\PostgreSQL\17\bin\psql.exe" -h 127.0.0.1 -p 5432 -U paystream -d paystream -f loadtest/seed.sql

bench:
	node loadtest/bench_driver.mjs
