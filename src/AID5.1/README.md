# AID Studio — редактор AID5.1

## Описание
AID5.1 - это WYSIWYG (What You See Is What You Get) редактор, построенный на базе Dear ImGui и DirectX 12. Проект представляет собой полнофункциональный редактор сцен с поддержкой Entity-Component-System (ECS), физики, рендеринга и интуитивного пользовательского интерфейса.

[ЛР 1 — Job System](../../../LAB1.md) · [ЛР 2 — Скриптинг](../../../LAB2.md)

При обычном запуске открывается **Relay Station**, демонстрационный уровень с роботом, шлюзом, ключ-картой и ловушкой. Десять OBJ-моделей лежат в [ScriptAssets/models](ScriptAssets/models). Они загружаются через Job System, рисуются цветными вершинами и получают освещение в DirectX 12.

## Карта подсистем

```mermaid
flowchart TD
    App["WinMain → Application"] --> State["StateManager → EditorState"]
    App --> Jobs["JobSystem: Streaming и Compute"]
    App --> Assets["ResourceManager"]
    App --> DX["D3D12Adapter"]
    State --> World["World: сущности и компоненты"]
    State --> GUI["EditorGUI / Dear ImGui"]
    State --> Render["RenderSystem"]
    State --> Scripts["ScriptSystem / CPython"]
    State --> Physics["PhysicsSystem"]
    GUI --> World
    GUI --> Jobs
    Physics --> World
    Scripts --> World
    Scripts --> Jobs
    Render --> World
    Render --> Assets
    Render --> Jobs
    Render --> DX
    Assets --> Jobs
    Assets --> DX
    Scripts --> Data["ScriptAssets: Python и JSON-префабы"]
    GUI --> Data
```

Стрелки показывают вызовы и зависимости. `Application` владеет рендер-адаптером, менеджером ресурсов и Job System. `EditorState` владеет миром и игровыми системами. Редактор вызывает те же системы отрисовки, которые рисуют сцену в Play. В Python остаются правила Relay Station, а C++ предоставляет ECS, ввод, запросы к миру и создание объектов.

## Основные возможности

### 🎨 Редактор интерфейса
- **Outliner** — поиск и выбор сущностей сцены. В **Scripts** доступны поведения Python, в **Model assets** — модели, в **Materials** — материалы.
- **Details** — свойства выбранной сущности, модель, материал, источник звука и поля поведения.
- **Viewport** - 3D окно просмотра сцены
- **Statistics** - статистика производительности и сцены
- **Content Browser** — фильтры **Meshes**, **Textures**, **Shaders**, **Materials**, **Audio** и **All**.
- **Console** - консоль вывода логов и команд
- **Toolbar** - панель инструментов с режимами Play/Edit

### 🎮 Режимы работы
- **Edit Mode** - режим редактирования сцены
- **Play Mode** - режим воспроизведения с активной физикой

### 🔧 Gizmo манипуляторы (ImGuizmo)
- **Translate** - перемещение объектов (Q)
- **Rotate** - поворот объектов (W)  
- **Scale** - масштабирование объектов (E)
- **World/Local** - переключение координатных систем (R)
- **Snap** - привязка к сетке

### 🏗️ ECS архитектура
- **Transform** - позиция, поворот, масштаб
- **Tag** - имя объекта
- **MeshRenderer** - визуальное представление
- **Rigidbody** - физическое тело
- **Collider** - коллайдер (Box/Sphere)
- **Camera** - камера

### ⚡ Физическая система
- Гравитация и столкновения
- Box и Sphere коллайдеры
- Триггеры
- Оптимизация "спящих" объектов
- Контроль контакта с землей

### 🎯 Системы
- **PhysicsSystem** - обработка физики
- **RenderSystem** - рендеринг объектов
- **CameraSystem** - управление камерой
- **DebugRenderSystem** - отладочная визуализация

## Технические требования

### Зависимости (vcpkg)
```json
{
  "dependencies": [
    {
      "name": "imgui",
      "features": [
        "dx12-binding",
        "win32-binding", 
        "docking-experimental"
      ]
    },
    "imguizmo"
  ]
}
```
### Системные требования
- Windows 10/11
- Visual Studio 2019/2022
- DirectX 12 совместимая видеокарта
- vcpkg для управления зависимостями

## Установка и сборка

### 1. Установка vcpkg (если не установлен)
```bash
git clone https://github.com/Microsoft/vcpkg.git
cd vcpkg
.\bootstrap-vcpkg.bat
.\vcpkg integrate install
```

### 2. Установка зависимостей
```bash
vcpkg install imgui[dx12-binding,win32-binding,docking-experimental]:x64-windows
vcpkg install imguizmo:x64-windows
```

### 3. Сборка проекта
1. Откройте `AID5.1.sln` в Visual Studio
2. Убедитесь что выбрана конфигурация `Debug x64` или `Release x64`
3. Соберите проект (Ctrl+Shift+B)

## Управление

### Камера (в режиме Edit)
- **ПКМ + WASD** — перемещение камеры, **Q/E** — движение вниз и вверх
- **Мышь** - поворот камеры (зажать правую кнопку)
- **Shift** - ускорение движения
- **Ctrl** - замедление движения

### Gizmo горячие клавиши
- **Q** - режим перемещения
- **W** - режим поворота
- **E** - режим масштабирования
- **R** - переключение World/Local

### Интерфейс
- **Play** запускает сцену, **Stop** и **Esc** возвращают в режим редактирования
- **F** приближает камеру к выбранной сущности
- **ЛКМ в 3D-виде** выделяет ближайший видимый объект. Щелчок по фону снимает выделение.
- **Delete** или **Edit → Delete Selection** удаляет выбранную сущность
- **Ctrl+Z** отменяет правку сцены. **Ctrl+Y** и **Ctrl+Shift+Z** повторяют её.
- В Edit сохраняются до 64 правок. При открытии или создании другого уровня история очищается.
- **Open Demo** заново открывает демонстрационный уровень
- **Window → Reset Layout** восстанавливает раскладку панелей

### Размещение ассетов в Edit

- Перетащите модель из **Content Browser → Meshes** или **Outliner → Model assets** в 3D-вид. Двойной щелчок создаёт объект в центре вида. Модели **Car** и **Skull** загружаются из [Chapter 11](../Chapter%2011%20Stenciling/StencilDemo/Models) в масштабе 0,25, как в пакетной загрузке ЛР 1.
- Перетащите текстуру на объект или в слот **Base Color**. Двойной щелчок по текстуре назначает её выделенному мешу. **Shift** при перетаскивании добавляет слой. Двойной щелчок по материалу открывает предпросмотр на сфере.
- У OBJ без UV движок проецирует текстуру на каждую грань. Пока у модели нет своей текстуры или материала, видны исходные цвета вершин. Для назначенной поверхности цвет задают **Base Color** и **Color** в **Details**.
- Перетащите WAV из **Audio** в 3D-вид для создания источника или на строку объекта в **Outliner** для привязки к нему. В **Details → Audio emitter** выберите **3D sound** и задайте **Radius**. Снятая галочка включает 2D-звук. [Настройка аудио](Assets/Audio/README.md)

## Архитектура проекта

```
AID5.1/
├── Components/          # ECS компоненты
│   ├── Transform.h
│   ├── Tag.h
│   ├── MeshRenderer.h
│   ├── Rigidbody.h
│   ├── Collider.h
│   └── Camera.h
├── Core/               # Основные классы
│   ├── Application.cpp/h
│   └── Timer.cpp/h
├── ECS/                # Entity-Component-System
│   ├── World.cpp/h
│   ├── Entity.h
│   ├── Component.h
│   └── System.h
├── Editor/             # Редактор интерфейса
│   └── EditorGUI.cpp/h
├── Physics/            # Физическая система
│   └── PhysicsSystem.cpp/h
├── Rendering/          # Система рендеринга
│   ├── D3D12Adapter.cpp/h
│   └── RenderAdapter.h
├── States/             # Состояния приложения
│   ├── EditorState.cpp/h
│   ├── GameplayState.cpp/h
│   └── StateManager.cpp/h
├── Systems/            # ECS системы
│   ├── RenderSystem.cpp/h
│   ├── CameraSystem.cpp/h
│   └── DebugRenderSystem.cpp/h
└── Utils/              # Утилиты
    └── Logger.cpp/h
```

## Особенности реализации

### Dear ImGui интеграция
- Полная поддержка docking
- Multi-viewport режим
- Кастомные стили и темы
- Интеграция с DirectX 12

### ImGuizmo манипуляторы
- 3D gizmo для трансформации объектов
- Поддержка snap режима
- World и Local координатные системы
- Визуальная обратная связь

### Физическая система
- Оптимизированная обработка коллизий
- Система "спящих" объектов для производительности
- Поддержка триггеров
- Реалистичная физика с гравитацией

### ECS система
- Эффективное управление компонентами
- Гибкая архитектура для расширения
- Оптимизированный доступ к данным

## Производительность
- Стабильные 60+ FPS
- Оптимизированная обработка коллизий
- Система "спящих" объектов
- Эффективный рендеринг

## Расширяемость
Проект спроектирован для легкого расширения:
- Добавление новых компонентов
- Создание новых систем
- Интеграция дополнительных библиотек
- Кастомизация интерфейса

## Отладка и логирование
- Встроенная система логирования
- Консоль в редакторе
- Статистика производительности
- Отладочная визуализация коллайдеров

---

**Версия:** 1.0.0  
**Автор:** AID5.1 Development Team  
**Лицензия:** Educational Use
