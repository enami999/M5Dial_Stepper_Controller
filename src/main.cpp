#include "M5Dial.h"
#include "esp_timer.h"

// ==========================================
// ハードウェア設定（PKSD507-A とのピン接続）
// ==========================================
// M5Dial Port.B (黒色Grove / 底面端子台)
#define PIN_PULSE    1   // パルス出力ピン (G1 / PULSE+ または CW+)
#define PIN_DIR      2   // 方向出力ピン   (G2 / DIR+ または CCW+)
#define PIN_ENABLE  -1   // 励磁OFFピン   (未使用時は -1)

// パルス入力方式の選択
// true : 1パルス方式 (PIN_PULSE: パルス列, PIN_DIR: 方向 High/Low)
// false: 2パルス方式 (PIN_PULSE: CWパルス, PIN_DIR: CCWパルス)
const bool USE_1PULSE_MODE = true;

// ==========================================
// 運転パラメータ
// ==========================================
const int MIN_SPEED_PPS = 100;      // 最小速度 (pps)
const int MAX_SPEED_PPS = 7200;    // 最大速度 (pps)
const int SPEED_STEP    = 100;      // ダイヤル1ノッチあたりの速度変更量

// 運転状態変数
volatile bool isRunning       = false; // 運転中フラグ
volatile bool isCW            = true;  // 正転(true) / 逆転(false)
volatile int  targetSpeedPPS  = 900;  // 設定目標速度 (pps)
volatile int  currentSpeedPPS = 0;     // 現在の出力速度 (pps)
volatile long totalSteps      = 0;     // 累積ステップ数

// ハードウェアタイマー管理（Watchdogリセットを防ぐ高精度タイマー）
esp_timer_handle_t pulseTimer = NULL;
volatile bool timerActive = false;

// ダイヤル＆UI管理
long oldEncoderPosition = 0;
M5Canvas canvas(&M5Dial.Display);
float animAngle = 0.0f; // 外周アニメーション用角度

// ==========================================
// 高精度パルス出力タイマーコールバック
// ==========================================
static void IRAM_ATTR onPulseTimer(void* arg) {
    if (currentSpeedPPS <= 0) return;

    static bool pulseState = false;
    pulseState = !pulseState;

    if (USE_1PULSE_MODE) {
        digitalWrite(PIN_DIR, isCW ? HIGH : LOW);
        digitalWrite(PIN_PULSE, pulseState ? HIGH : LOW);
    } else {
        int activePin = isCW ? PIN_PULSE : PIN_DIR;
        int idlePin   = isCW ? PIN_DIR : PIN_PULSE;
        digitalWrite(idlePin, LOW);
        digitalWrite(activePin, pulseState ? HIGH : LOW);
    }

    // パルスの立ち下がり時にステップ数をカウント
    if (!pulseState) {
        if (isCW) {
            totalSteps++;
        } else {
            totalSteps--;
        }
    }
}

// ==========================================
// 加減速制御＆パルス周波数更新処理
// ==========================================
void updateMotorControl() {
    static unsigned long lastUpdate = 0;
    static uint64_t lastHalfPeriodUs = 0;
    unsigned long now = millis();
    if (now - lastUpdate < 10) return; // 10ms周期でスムーズに加減速
    lastUpdate = now;

    int target = isRunning ? targetSpeedPPS : 0;

    // スムーズな台形加減速
    if (currentSpeedPPS < target) {
        currentSpeedPPS += 25;
        if (currentSpeedPPS > target) currentSpeedPPS = target;
    } else if (currentSpeedPPS > target) {
        currentSpeedPPS -= 35;
        if (currentSpeedPPS < target) currentSpeedPPS = target;
    }

    // タイマー周期の更新
    if (currentSpeedPPS > 0) {
        uint64_t halfPeriodUs = 500000ULL / currentSpeedPPS;
        if (halfPeriodUs < 10) halfPeriodUs = 10; // 最小幅ガード

        if (!timerActive || halfPeriodUs != lastHalfPeriodUs) {
            if (timerActive) {
                esp_timer_stop(pulseTimer);
            }
            esp_timer_start_periodic(pulseTimer, halfPeriodUs);
            timerActive = true;
            lastHalfPeriodUs = halfPeriodUs;
        }
    } else {
        if (timerActive) {
            esp_timer_stop(pulseTimer);
            timerActive = false;
            lastHalfPeriodUs = 0;
            digitalWrite(PIN_PULSE, LOW);
            digitalWrite(PIN_DIR, LOW);
        }
    }
}

// ==========================================
// 画面描画関数（丸型スピードメーターUI）
// ==========================================
void drawUI() {
    canvas.fillSprite(BLACK);

    // 1. 上部: 回転方向バッジ [ CW ↻ ] / [ CCW ↺ ]
    canvas.setTextDatum(middle_center);
    if (isCW) {
        canvas.fillRoundRect(35, 14, 170, 32, 6, 0x031F); // 濃いシアン背景
        canvas.drawRoundRect(35, 14, 170, 32, 6, 0x07FF); // シアン枠
        canvas.setTextColor(0x07FF, 0x031F);
        canvas.setTextSize(1.6);
        canvas.drawString("CW [ ↻ 正転 ]", 120, 30);
    } else {
        canvas.fillRoundRect(35, 14, 170, 32, 6, 0x3180); // 濃いイエロー背景
        canvas.drawRoundRect(35, 14, 170, 32, 6, 0xFFE0); // イエロー枠
        canvas.setTextColor(0xFFE0, 0x3180);
        canvas.setTextSize(1.6);
        canvas.drawString("CCW [ ↺ 逆転 ]", 120, 30);
    }

    // 2. 中央: 運転ステータス & 速度表示
    if (isRunning) {
        // RUN状態
        canvas.fillRoundRect(70, 56, 100, 26, 4, 0x07E0); // 鮮やかな緑
        canvas.setTextColor(BLACK, 0x07E0);
        canvas.setTextSize(1.6);
        canvas.drawString("● RUNNING", 120, 69);
    } else {
        // STOP状態
        canvas.fillRoundRect(75, 56, 90, 26, 4, 0x39E7); // グレー
        canvas.setTextColor(WHITE, 0x39E7);
        canvas.setTextSize(1.6);
        canvas.drawString("■ STOPPED", 120, 69);
    }

    // 速度数値（特大デジタル表示）
    char speedStr[16];
    //snprintf(speedStr, sizeof(speedStr), "%d", targetSpeedPPS);
    double Hz = (double)targetSpeedPPS / 1000 ;
    double periodT = 1000/ (double)targetSpeedPPS; 
    snprintf(speedStr, sizeof(speedStr), "%1.2f/%1.2f", Hz,periodT);
    canvas.setTextColor(WHITE, BLACK);
    canvas.setTextSize(4.2);
    canvas.drawString(speedStr, 120, 110);

    canvas.setTextColor(WHITE, BLACK);
    canvas.setTextSize(1.5);
    canvas.drawString("Frequency  /  period   ", 120, 142);

    // 3. 下部: 累積ステップ数 & 操作ガイド
    char stepStr[32];
    snprintf(stepStr, sizeof(stepStr), "Step: %+ld", totalSteps);
    canvas.fillRoundRect(25, 162, 190, 30, 6, 0x18C3);
    canvas.drawRoundRect(25, 162, 190, 30, 6, 0x4208);
    canvas.setTextColor(0x07FF, 0x18C3);
    canvas.setTextSize(1.5);
    canvas.drawString(stepStr, 120, 177);

    // 最下部ガイドテキスト
    canvas.setTextColor(0x7BEF, BLACK);
    canvas.setTextSize(1.2);
    canvas.drawString("Btn: RUN/STOP | Tap: Dir", 120, 206);

    // 4. 外周メーター（スピードゲージ＆回転アニメーション）
    canvas.drawCircle(120, 120, 118, 0x2104); // 外枠

    // 速度に応じたゲージ（0〜270度）
    float speedRatio = (float)(targetSpeedPPS - MIN_SPEED_PPS) / (float)(MAX_SPEED_PPS - MIN_SPEED_PPS);
    if (speedRatio > 1.0f) speedRatio = 1.0f;
    int gaugeAngle = (int)(speedRatio * 270.0f);
    uint16_t gaugeColor = (targetSpeedPPS > 5000) ? 0xF800 : ((targetSpeedPPS > 2500) ? 0xFDA0 : 0x07E0);
    canvas.drawArc(120, 120, 113, 117, 135, 135 + gaugeAngle, gaugeColor);

    // 回転中の外周動的アニメーション
    if (isRunning) {
        if (isCW) {
            animAngle += (currentSpeedPPS / 200.0f);
            if (animAngle >= 360.0f) animAngle -= 360.0f;
        } else {
            animAngle -= (currentSpeedPPS / 200.0f);
            if (animAngle < 0.0f) animAngle += 360.0f;
        }
        canvas.drawArc(120, 120, 108, 112, (int)animAngle, (int)animAngle + 45, WHITE);
    }

    // 画面へ一括転送
    canvas.pushSprite(0, 0);
}

// ==========================================
// セットアップ
// ==========================================
void setup() {
    auto cfg = M5.config();
    M5Dial.begin(cfg, true, false); // enableEncoder=true, enableRFID=false

    Serial.begin(115200);
    M5Dial.Display.setBrightness(180);

    // ピン初期設定
    pinMode(PIN_PULSE, OUTPUT);
    pinMode(PIN_DIR, OUTPUT);
    digitalWrite(PIN_PULSE, LOW);
    digitalWrite(PIN_DIR, LOW);

    if (PIN_ENABLE >= 0) {
        pinMode(PIN_ENABLE, OUTPUT);
        digitalWrite(PIN_ENABLE, LOW); // 励磁ON
    }

    // スプライト作成
    canvas.createSprite(240, 240);

    // 高精度ハードウェアタイマーの作成 (Watchdogリセットを完全回避)
    const esp_timer_create_args_t timerArgs = {
        .callback = &onPulseTimer,
        .arg = NULL,
        .name = "stepper_pulse_timer"
    };
    esp_timer_create(&timerArgs, &pulseTimer);

    oldEncoderPosition = M5Dial.Encoder.read();
    oldEncoderPosition = (oldEncoderPosition * 4) / 4;
}

// ==========================================
// メインループ
// ==========================================
void loop() {
    M5Dial.update();

    // 1. ダイヤル回転で速度調整（4カウント＝1クリック毎）
    long newPosition = M5Dial.Encoder.read();
    newPosition = newPosition - (newPosition % 4);
    long diff = newPosition - oldEncoderPosition;
    //if (abs(diff) >= 4) {
        int steps = diff / 4;
        oldEncoderPosition = newPosition;
        //oldEncoderPosition += steps * 4;

        targetSpeedPPS += (steps * SPEED_STEP);
        targetSpeedPPS = constrain(targetSpeedPPS, MIN_SPEED_PPS, MAX_SPEED_PPS);
    //}

    // 2. ダイヤル中央ボタンクリックで RUN / STOP 切り替え
    if (M5Dial.BtnA.wasPressed()) {
        isRunning = !isRunning;
    }

    // 3. 画面タップで回転方向（CW ↻ / CCW ↺）切り替え
    if (M5Dial.Touch.getDetail().wasClicked()) {
        isCW = !isCW;
    }

    // モーター加減速＆パルス制御の更新
    updateMotorControl();

    // 画面描画更新（約30fps）
    drawUI();
    delay(30);
}
