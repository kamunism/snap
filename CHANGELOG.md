# Changelog

## [0.2.0] — 2026-12-18

### Added
- Рекурсивный обход каталогов при `save` и `restore`
- Команда `status` (A / M / D)
- Поддержка `.snapignore` с glob-паттернами
- `restore` по имени снимка и по `latest`

### Changed
- `restore` теперь удаляет файлы, которых не было в целевом снимке
