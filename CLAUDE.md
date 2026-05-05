# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Running the Project

Open `hexxagon_v2-2.html` directly in a browser. No build step, no server required — the app is fully self-contained with no external dependencies.

## Architecture

The entire application lives in **`hexxagon_v2-2.html`** (~1,167 lines). It contains embedded CSS, JavaScript, and HTML for three screens: setup, editor, and game.

### Coordinate System

Hexagons use axial coordinates `(q, r)`. At startup, precomputed lookup tables are built:
- `QC[i]`, `RC[i]` — coordinate arrays indexed by cell index
- `IDX[q][r]` — maps coordinates to linear index
- `ADJ6[i]`, `ADJ12[i]` — 6-adjacent (clone targets) and 12-adjacent (jump targets) neighbors for each cell
- `h2p(q, r)` / `p2h(x, y)` — convert between hex coords and canvas pixels

### Game State

All runtime state lives in the global object `G`:
- `board` — `Uint8Array(61)` where `0=empty`, `1=green`, `2=red`, `3=blocked`
- `currentPlayer`, `humanPlayer` — whose turn and who is human
- `difficulty` — `0` (Newbie, random) through `5` (Monster, deep search)
- `selectedCell`, `validMoves` — current selection and legal destinations
- `undoStack` — array of board snapshots for undo
- `jumpAnim`, `cloneAnim` — active animation descriptors
- `screen` — `'setup'` | `'editor'` | `'game'`

### AI Engine

Two alpha-beta minimax implementations:

**Standard AI** (`abSearch` / `idSearch`): Used for difficulties 0–4. Features iterative deepening, transposition table (800k entries, Zobrist hashing), killer moves, and history heuristics.

**Strong AI** (`abSearchStrong` / `idSearchStrong`): Used for difficulty 5 (Monster). Adds piece-square tables (PST), frontier/cluster evaluation, null-move pruning, late move reduction (LMR), and an endgame solver (activates when ≤8 empty cells remain).

Depth/time per difficulty:
- `2` (Hard): 12-ply, 1 s
- `3` (Expert): 18-ply, 2 s
- `4` (Master): 24-ply, 4 s
- `5` (Monster): up to 28-ply, phase-adaptive time

### Move Rules

- **Clone**: move to any cell in `ADJ6` (1-hex distance) — piece is copied, count increases
- **Jump**: move to any cell in `ADJ12` (2-hex distance) — piece moves, count stays same
- After either move, all adjacent opponent pieces are captured

Key functions: `cellMoves(board, cell, player)`, `allMoves(board, player)`, `applyMoveB(board, move)`.

### Rendering

Canvas 2D API, 60fps via `requestAnimationFrame`. Hexagons are drawn as filled polygons; pieces are gradient-filled spheres with a 3D highlight. Animations:
- Jump: parabolic arc with squash/stretch at landing
- Clone: scale-in effect
- Captured pieces: scale-out effect

### Sound

OGG files (`clone_v3.ogg`, `jump_v3.ogg`, `capture_v3.ogg`) are loaded at startup and played via the Web Audio API. Some are also embedded as Base64 strings in the HTML.

### Localization

All UI strings are in the `L` object at the top of the script, keyed by language code (`'ru'` / `'en'`). The active language is stored in `G.lang`.
