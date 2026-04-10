#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_log.h"

static const char *TAG = "INVADERS";


// PINES
static const int ROW_PINS[5]   = {13, 27, 33,  4, 15};
static const int COL_R_PINS[5] = {12, 26, 32, 18,  0};
static const int COL_G_PINS[5] = {14, 25, 23,  5,  2};

#define BTN_LEFT   19
#define BTN_SHOOT  21
#define BTN_RIGHT  22


// CONSTANTES

#define GRID_ROWS  5
#define GRID_COLS  5
#define PLAYER_ROW 5

#define MAX_BULLETS 4

// Enemigos: grilla de 2 filas x 5 columnas = 10 maximo
#define ENEMY_ROWS 2
#define ENEMY_COLS 5

// Velocidad de movimiento lateral de enemigos por nivel (ms)
static const int ENEMY_MOVE_MS[3] = {1000, 700, 450};
// Velocidad de balas por nivel (ms)
static const int BULLET_SPEED_MS[3] = {180, 140, 100};

#define DISPLAY_PERIOD_US 3500


// ESTRUCTURAS

typedef enum {
    STATE_LEVEL_INTRO,
    STATE_PLAYING,
    STATE_GAME_OVER,
    STATE_WIN_LEVEL,
} GameState;

typedef struct { int row, col; bool active; } Bullet;


// ESTADO GLOBAL

static GameState g_state      = STATE_LEVEL_INTRO;
static int       g_level      = 0;
static int       g_player_col = 2;

static Bullet g_bullets[MAX_BULLETS];

// Grilla de enemigos: true = vivo, false = muerto
static bool g_enemy_grid[ENEMY_ROWS][ENEMY_COLS];

// Posicion de la grilla entera en el tablero
// enemy_base_row: fila superior de la grilla
// enemy_base_col: columna izquierda de la grilla
static int g_enemy_base_row = 0;
static int g_enemy_base_col = 0;
static int g_enemy_dir      = 1;  // 1=derecha, -1=izquierda

// Framebuffer: 0=off, 1=verde, 2=rojo
static uint8_t g_fb[GRID_ROWS][GRID_COLS];




static void fb_clear(void)                      { memset(g_fb, 0, sizeof(g_fb)); }
static void fb_fill(uint8_t c)                  { memset(g_fb, c, sizeof(g_fb)); }
static void fb_set(int r, int c, uint8_t color) {
    if (r >= 0 && r < GRID_ROWS && c >= 0 && c < GRID_COLS)
        g_fb[r][c] = color;
}


// ISR DISPLAY  barrido por filas

static volatile int disp_row = 0;

static void IRAM_ATTR display_isr(void *arg)
{
    int prev = (disp_row + GRID_ROWS - 1) % GRID_ROWS;
    gpio_set_level(ROW_PINS[prev], 0);

    for (int c = 0; c < GRID_COLS; c++) {
        gpio_set_level(COL_G_PINS[c], 0);
        gpio_set_level(COL_R_PINS[c], 0);
    }

    int r = disp_row;
    for (int c = 0; c < GRID_COLS; c++) {
        uint8_t pix = g_fb[r][c];
        if (pix == 1 || pix == 3) gpio_set_level(COL_G_PINS[c], 1);
        if (pix == 2 || pix == 3) gpio_set_level(COL_R_PINS[c], 1);
    }
    gpio_set_level(ROW_PINS[r], 1);
    disp_row = (disp_row + 1) % GRID_ROWS;
}


// GPIO INIT

static void gpio_init_all(void)
{
    for (int i = 0; i < GRID_ROWS; i++) {
        gpio_reset_pin(ROW_PINS[i]);
        gpio_set_direction(ROW_PINS[i], GPIO_MODE_OUTPUT);
        gpio_set_level(ROW_PINS[i], 0);
        gpio_set_drive_capability(ROW_PINS[i], GPIO_DRIVE_CAP_3);
    }
    for (int i = 0; i < GRID_COLS; i++) {
        gpio_reset_pin(COL_G_PINS[i]);
        gpio_set_direction(COL_G_PINS[i], GPIO_MODE_OUTPUT);
        gpio_set_level(COL_G_PINS[i], 0);
        gpio_set_drive_capability(COL_G_PINS[i], GPIO_DRIVE_CAP_3);

        gpio_reset_pin(COL_R_PINS[i]);
        gpio_set_direction(COL_R_PINS[i], GPIO_MODE_OUTPUT);
        gpio_set_level(COL_R_PINS[i], 0);
        gpio_set_drive_capability(COL_R_PINS[i], GPIO_DRIVE_CAP_3);
    }

    gpio_set_pull_mode(15, GPIO_FLOATING);
    gpio_set_pull_mode(0,  GPIO_FLOATING);
    gpio_set_pull_mode(2,  GPIO_PULLDOWN_ONLY);
    gpio_set_pull_mode(12, GPIO_FLOATING);

    gpio_reset_pin(BTN_LEFT);
    gpio_set_direction(BTN_LEFT, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BTN_LEFT, GPIO_PULLUP_ONLY);

    gpio_reset_pin(BTN_SHOOT);
    gpio_set_direction(BTN_SHOOT, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BTN_SHOOT, GPIO_PULLUP_ONLY);

    gpio_reset_pin(BTN_RIGHT);
    gpio_set_direction(BTN_RIGHT, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BTN_RIGHT, GPIO_PULLUP_ONLY);
}


// DEBOUNCE

#define DEBOUNCE_MS 50

typedef struct {
    int pin;
    bool last_stable, current;
    TickType_t last_change;
} Button;

static Button btn_left  = {BTN_LEFT,  true, true, 0};
static Button btn_shoot = {BTN_SHOOT, true, true, 0};
static Button btn_right = {BTN_RIGHT, true, true, 0};

static bool btn_pressed(Button *b)
{
    bool raw = gpio_get_level(b->pin);
    TickType_t now = xTaskGetTickCount();
    if (raw != b->current) {
        b->current = raw;
        b->last_change = now;
    }
    if ((now - b->last_change) >= pdMS_TO_TICKS(DEBOUNCE_MS)) {
        if (b->last_stable != b->current) {
            b->last_stable = b->current;
            if (!b->last_stable) return true;
        }
    }
    return false;
}


// ENEMIGOS 

// Contar enemigos vivos
static int count_enemies(void)
{
    int n = 0;
    for (int r = 0; r < ENEMY_ROWS; r++)
        for (int c = 0; c < ENEMY_COLS; c++)
            if (g_enemy_grid[r][c]) n++;
    return n;
}

// Encontrar la columna viva mas a la izquierda (relativa a la grilla)
static int enemy_left_edge(void)
{
    for (int c = 0; c < ENEMY_COLS; c++)
        for (int r = 0; r < ENEMY_ROWS; r++)
            if (g_enemy_grid[r][c]) return c;
    return 0;
}

// Encontrar la columna viva mas a la derecha (relativa a la grilla)
static int enemy_right_edge(void)
{
    for (int c = ENEMY_COLS - 1; c >= 0; c--)
        for (int r = 0; r < ENEMY_ROWS; r++)
            if (g_enemy_grid[r][c]) return c;
    return 0;
}

// Encontrar la fila viva mas abajo (relativa a la grilla)
static int enemy_bottom_edge(void)
{
    for (int r = ENEMY_ROWS - 1; r >= 0; r--)
        for (int c = 0; c < ENEMY_COLS; c++)
            if (g_enemy_grid[r][c]) return r;
    return 0;
}

// Mover enemigos: lateral, y bajar al tocar borde
// Retorna true si un enemigo llego a la fila del jugador
static bool move_enemies(void)
{
    // Calcular bordes reales en el tablero
    int left_col  = g_enemy_base_col + enemy_left_edge();
    int right_col = g_enemy_base_col + enemy_right_edge();

    // Intentar mover lateralmente
    int next_col = g_enemy_base_col + g_enemy_dir;
    int next_left  = next_col + enemy_left_edge();
    int next_right = next_col + enemy_right_edge();

    if (next_left < 0 || next_right >= GRID_COLS) {
        // Toca borde: bajar una fila y cambiar direccion
        g_enemy_base_row++;
        g_enemy_dir = -g_enemy_dir;
    } else {
        // Mover lateralmente
        g_enemy_base_col = next_col;
    }

    // Verificar si algun enemigo vivo llego a la fila del jugador
    int bottom_row = g_enemy_base_row + enemy_bottom_edge();
    return (bottom_row >= PLAYER_ROW);
}

// Crear oleada segun nivel
static void spawn_wave(int level)
{
    // Nivel 0: 1 fila, columnas alternas (3 enemigos)
    // Nivel 1: 1 fila completa (5 enemigos)
    // Nivel 2: 2 filas completas (10 enemigos)
    memset(g_enemy_grid, 0, sizeof(g_enemy_grid));

    if (level == 0) {
        for (int c = 0; c < ENEMY_COLS; c++)
            if (c % 2 == 0) g_enemy_grid[0][c] = true;
    } else if (level == 1) {
        for (int c = 0; c < ENEMY_COLS; c++)
            g_enemy_grid[0][c] = true;
    } else {
        for (int r = 0; r < ENEMY_ROWS; r++)
            for (int c = 0; c < ENEMY_COLS; c++)
                g_enemy_grid[r][c] = true;
    }

    g_enemy_base_row = 0;
    g_enemy_base_col = 0;
    g_enemy_dir = 1;
}


// BALAS

static void fire_bullet(void)
{
    for (int i = 0; i < MAX_BULLETS; i++) {
        if (!g_bullets[i].active) {
            g_bullets[i].active = true;
            g_bullets[i].row = PLAYER_ROW - 1;
            g_bullets[i].col = g_player_col;
            return;
        }
    }
}


// COLISIONES

static void check_collisions(void)
{
    for (int b = 0; b < MAX_BULLETS; b++) {
        if (!g_bullets[b].active) continue;

        // Convertir posicion de bala a coordenadas de la grilla
        int gr = g_bullets[b].row - g_enemy_base_row;
        int gc = g_bullets[b].col - g_enemy_base_col;

        // Chequear posicion exacta y adyacentes (anti pass-through)
        for (int dr = -1; dr <= 1; dr++) {
            int check_r = gr + dr;
            if (check_r < 0 || check_r >= ENEMY_ROWS) continue;
            if (gc >= 0 && gc < ENEMY_COLS && g_enemy_grid[check_r][gc]) {
                g_enemy_grid[check_r][gc] = false;
                g_bullets[b].active = false;
                ESP_LOGI(TAG, "HIT! grid[%d][%d] — quedan %d",
                         check_r, gc, count_enemies());
                break;
            }
        }
    }
}

// Jugador golpeado?
static bool check_player_hit(void)
{
    for (int r = 0; r < ENEMY_ROWS; r++)
        for (int c = 0; c < ENEMY_COLS; c++)
            if (g_enemy_grid[r][c]) {
                int real_row = g_enemy_base_row + r;
                int real_col = g_enemy_base_col + c;
                if (real_row >= PLAYER_ROW && real_col == g_player_col)
                    return true;
            }
    return false;
}


// RENDER

static void render_game(void)
{
    fb_clear();

    // Jugador verde
    fb_set(PLAYER_ROW, g_player_col, 1);

    // Balas verde
    for (int i = 0; i < MAX_BULLETS; i++)
        if (g_bullets[i].active)
            fb_set(g_bullets[i].row, g_bullets[i].col, 1);

    // Enemigos rojo — posicion real = base + offset en la grilla
    for (int r = 0; r < ENEMY_ROWS; r++)
        for (int c = 0; c < ENEMY_COLS; c++)
            if (g_enemy_grid[r][c])
                fb_set(g_enemy_base_row + r, g_enemy_base_col + c, 2);
}


// RESET

static void game_reset(void)
{
    memset(g_bullets, 0, sizeof(g_bullets));
}


// GAME TASK

static void game_task(void *pvParam)
{
    TickType_t last_enemy_move  = 0;
    TickType_t last_bullet_move = 0;
    TickType_t intro_start      = 0;
    int        wave_num         = 0;  // oleadas dentro del nivel

    g_level      = 0;
    g_state      = STATE_LEVEL_INTRO;
    g_player_col = 2;
    game_reset();

    while (1) {
        TickType_t now = xTaskGetTickCount();

        // ===== INTRO DEL NIVEL =====
        
        if (g_state == STATE_LEVEL_INTRO) {
            fb_clear();
            int dots = g_level + 1;
            if (dots == 1) {
                fb_set(0, 2, 1);
            } else if (dots == 2) {
                fb_set(0, 1, 1);
                fb_set(0, 3, 1);
            } else {
                fb_set(0, 1, 1);
                fb_set(0, 2, 1);
                fb_set(0, 3, 1);
            }
            if (intro_start == 0) intro_start = now;
            if ((now - intro_start) >= pdMS_TO_TICKS(2000)) {
                intro_start = 0;
                g_player_col = 2;
                game_reset();
                wave_num = 0;
                spawn_wave(g_level);
                last_enemy_move  = now;
                last_bullet_move = now;
                g_state = STATE_PLAYING;
                ESP_LOGI(TAG, "Nivel %d — FIGHT! (%d enemigos)",
                         g_level + 1, count_enemies());
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        // ===== GAME OVER =====
        if (g_state == STATE_GAME_OVER) {
            ESP_LOGI(TAG, "GAME OVER");
            fb_fill(2);
            vTaskDelay(pdMS_TO_TICKS(3000));
            g_level      = 0;
            g_player_col = 2;
            game_reset();
            g_state     = STATE_LEVEL_INTRO;
            intro_start = 0;
            continue;
        }

        // ===== NIVEL COMPLETADO =====
        if (g_state == STATE_WIN_LEVEL) {
            ESP_LOGI(TAG, "Nivel %d completado!", g_level + 1);
            for (int i = 0; i < 4; i++) {
                fb_fill(1);
                vTaskDelay(pdMS_TO_TICKS(200));
                fb_clear();
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            g_level++;
            if (g_level > 2) g_level = 0;
            g_player_col = 2;
            game_reset();
            g_state     = STATE_LEVEL_INTRO;
            intro_start = 0;
            continue;
        }

        // ===== JUGANDO =====

        // --- Botones ---
        if (btn_pressed(&btn_left) && g_player_col > 0)
            g_player_col--;
        if (btn_pressed(&btn_right) && g_player_col < GRID_COLS - 1)
            g_player_col++;
        if (btn_pressed(&btn_shoot))
            fire_bullet();

        //  Mover balas (velocidad segun nivel) 
        if ((now - last_bullet_move) >= pdMS_TO_TICKS(BULLET_SPEED_MS[g_level])) {
            for (int i = 0; i < MAX_BULLETS; i++) {
                if (g_bullets[i].active) {
                    g_bullets[i].row--;
                    if (g_bullets[i].row < 0)
                        g_bullets[i].active = false;
                }
            }
            last_bullet_move = now;
            check_collisions();
        }

        //  Mover enemigos: lateral + bajar al tocar borde 
        if ((now - last_enemy_move) >= pdMS_TO_TICKS(ENEMY_MOVE_MS[g_level])) {
            bool reached = move_enemies();
            last_enemy_move = now;
            check_collisions();

            // Enemigos llegaron abajo → game over
            if (reached) {
                g_state = STATE_GAME_OVER;
                continue;
            }
        }

        //  Colision general 
        check_collisions();

        //  Jugador golpeado directamente 
        if (check_player_hit()) {
            g_state = STATE_GAME_OVER;
            continue;
        }

        //  Oleada eliminada? 
        if (count_enemies() == 0) {
            wave_num++;
            ESP_LOGI(TAG, "Oleada %d eliminada!", wave_num);

            // Flash rapido verde
            fb_fill(1);
            vTaskDelay(pdMS_TO_TICKS(300));

            if (wave_num >= 3) {
                // 3 oleadas completadas = nivel completado
                g_state = STATE_WIN_LEVEL;
                continue;
            }

            // Nueva oleada con el mismo nivel
            spawn_wave(g_level);
            last_enemy_move = now;
        }

        render_game();
        vTaskDelay(pdMS_TO_TICKS(16));
    }
}


// DISPLAY TASK
static void display_task(void *pvParam)
{
    esp_timer_handle_t timer;
    esp_timer_create_args_t args = {
        .callback = display_isr, .arg = NULL, .name = "disp"
    };
    esp_timer_create(&args, &timer);
    esp_timer_start_periodic(timer, DISPLAY_PERIOD_US);
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}

// APP MAIN
void app_main(void)
{
    srand(esp_random());
    gpio_init_all();
    fb_clear();

    ESP_LOGI(TAG, "=== SPACE INVADERS 5x5 ===");

    xTaskCreatePinnedToCore(display_task, "display", 2048, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(game_task,    "game",    4096, NULL,  5, NULL, 0);
}