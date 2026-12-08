# Подготовка релиза

Готовые бинарные сборки лучше публиковать через GitHub Releases, а не хранить в репозитории.

## Перед публикацией

1. Соберите `Release|x64`.
2. Сверьте версию в главном окне, About, ресурсах обоих EXE, имени архива и тексте релиза.
3. Вручную проверьте запуск без Visual Studio через `Start_IRPFFmpeg.exe`, воспроизведение радио и локального трека, запись MP3 и, если затронута запись, FLAC.
4. Проверьте скриншоты обычного режима во время эфира в светлой и тёмной темах, вкладки локальной музыки во время воспроизведения и компактного режима со спектром и без него. Проверьте ссылки в обоих README и убедитесь, что снимки не показывают личные данные.
5. Проверьте запуск без `app.dat` в отдельной тестовой папке. Не удаляйте рабочий файл настроек.

## Схема assets

Релизы разделяют сторонние DLL и файлы проекта.

`IRPFFmpeg-support-win-x64.zip` - стабильный DLL-support архив. Он содержит только сторонние runtime DLL в папке `heap_dll` и не привязан к версии приложения. Публикуйте его заново только тогда, когда меняется набор DLL.

`IRPFFmpeg-vX.Y.Z-project-win-x64.zip` - версионный project-архив. Он содержит только файлы проекта IRPFFmpeg и не содержит сторонних DLL.

Начиная с `v1.1.0`, версионные релизы должны включать только файлы проекта. Не публикуйте новый большой support-архив при изменении `.exe`, `Language/*.lng`, документации, загрузчика или других файлов проекта.

## DLL-Support Архив

Состав `IRPFFmpeg-support-win-x64.zip`:

```text
IRPFFmpeg-support-win-x64.zip
  heap_dll/
    avcodec-62.dll
    avfilter-11.dll
    avformat-62.dll
    avutil-60.dll
    jpeg62.dll
    libpng16.dll
    SDL2.dll
    SDL2_image.dll
    swresample-6.dll
    swscale-9.dll
    turbojpeg.dll
    zlib1.dll
```

Не добавляйте в этот архив `Start_IRPFFmpeg.exe`, `IRPFFmpeg.exe`, `Language`, `playlist.m3u`, `app.dat`, README, docs или другие файлы проекта.

## Project Архив

Состав `IRPFFmpeg-vX.Y.Z-project-win-x64.zip`:

```text
IRPFFmpeg-vX.Y.Z-project-win-x64.zip
  Start_IRPFFmpeg.exe
  IRPFFmpeg.exe
  LICENSE
  THIRD_PARTY_NOTICES.md
  README.md
  README_RU.md
  CHANGELOG.md
  playlist.m3u
  app.dat
  Language/
    english.lng
    russian.lng
  docs/
    ARCHITECTURE.md
    BUILD.md
    GITHUB_REPOSITORY.md
    RELEASE.md
    USER_GUIDE.md
```

Начиная с `v1.2.1`, в project-архив включаются специально подготовленные стартовые `playlist.m3u` и `app.dat`. Не копируйте рабочие экземпляры: в них могут быть личные станции, пути к добавленным M3U и музыкальным папкам, последняя станция и сведения о прослушанных треках. При обновлении существующей установки пользователь должен сохранить свои файлы, а не заменить их стартовыми.

Не добавляйте в project-архив `heap_dll` и сторонние DLL.

## Runtime Layout

Минимальная рабочая папка пользователя после распаковки DLL-support и project-архивов:

```text
Start_IRPFFmpeg.exe
IRPFFmpeg.exe
heap_dll/
  avcodec-62.dll
  avfilter-11.dll
  avformat-62.dll
  avutil-60.dll
  jpeg62.dll
  libpng16.dll
  SDL2.dll
  SDL2_image.dll
  swresample-6.dll
  swscale-9.dll
  turbojpeg.dll
  zlib1.dll
Language/
  english.lng
  russian.lng
LICENSE
THIRD_PARTY_NOTICES.md
```

Во время работы приложение может создать:

```text
app.dat
local_fc.dat
playlist.m3u
Rec/
cover_cache/
debug_log.txt
```

Эти runtime-файлы не должны попадать в git и не должны автоматически попадать в project-архив.

## Не Включать

Не включайте в релизные архивы:

- `.pdb`, `.obj`, `.tlog`, `.log`;
- `.vs/`;
- `cover_cache/`;
- `local_fc.dat` и `local_fc.dat.tmp`;
- `Rec/`;
- скриншоты из `docs/assets/`;
- `heap_dll` внутри project-архива;
- файлы проекта внутри DLL-support архива;
- личные плейлисты и пользовательские настройки.

## Лицензии

Код IRPFFmpeg распространяется под MIT License. Файл `LICENSE` должен быть рядом с приложением в project-архиве.

Сторонние DLL распространяются по своим лицензиям:

- FFmpeg DLL - LGPL/GPL согласно конкретной сборке FFmpeg;
- SDL2 и SDL2_image - zlib license;
- libpng, zlib, jpeg/libjpeg-turbo и другие runtime-компоненты - согласно их собственным лицензиям.

Для FFmpeg важно сохранить динамическую линковку через DLL и приложить информацию о конкретной сборке: license text, build configuration и соответствующий source offer/source archive, если публикуется бинарный релиз.

Подробности собраны в `THIRD_PARTY_NOTICES.md`.

## Старый Формат

Старый формат `IRPFFmpeg-vX.Y.Z-support-win-x64.zip`, где в одном архиве лежали DLL и файлы проекта, больше не использовать. Он зря занимал место на GitHub при каждом изменении файлов проекта, хотя сторонние DLL не менялись.

## Текст Релиза

Шаблон:

```markdown
## IRPffmpeg X.Y.Z

### What's new
- ...

### Fixes
- ...

### Installation
Download the archive with the required libraries:
[IRPFFmpeg-support-win-x64.zip](https://github.com/AsSergjo/IRPFFmpeg/releases/download/v1.0.3/IRPFFmpeg-support-win-x64.zip)

For a new installation, download the support archive from the link above and `IRPFFmpeg-vX.Y.Z-project-win-x64.zip` from the Assets section of this release. Extract both archives into the same folder, then run `Start_IRPFFmpeg.exe`.

To update an installation that already has `heap_dll`, close the player and extract only the project archive. Back up your existing `app.dat` and `playlist.m3u` and skip replacing them.

### Requirements
- Windows 10/11 x64.

### Known limitations
- The FFmpeg license depends on the specific DLL build.
```

## Проверка Перед Публикацией

Проверьте архивы на чистой папке:

1. Распакуйте DLL-support архив.
2. Распакуйте project-архив в ту же папку.
3. Запустите `Start_IRPFFmpeg.exe`.
4. Убедитесь, что нет сообщения о недостающих DLL.
5. Воспроизведите поток.
6. Закройте приложение и проверьте повторный запуск.
