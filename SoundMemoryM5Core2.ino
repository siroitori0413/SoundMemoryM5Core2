#include <Wire.h>
#include <MFRC522_I2C.h>
#include "ClosedCube_TCA9548A.h"
#include <SD.h>
#include "M5Module_Audio.h"
#include <SPI.h>
#include <M5GFX.h>
#include <M5Unified.h>

// WAVヘッダを解析して音声データの開始位置とパラメータを取得
// ※ Arduinoの自動プロトタイプ生成は最初の関数の直前に挿入されるため、
//   関数の引数で使う型は、最初の関数定義より前に置く必要がある
struct WavHeader {
    uint32_t sampleRate;
    uint16_t bitsPerSample;
    uint16_t numChannels;
    uint32_t dataSize;
};

#define PIN_SDA 32
#define PIN_SCL 33

#define WIRE Wire
#define WIRE Wire1
#define RFID_ADDRESS 0x28
#define PaHub_I2C_ADDRESS 0x70
#define RFID_READER_COUNT 2  // 利用するRFIDリーダーの数

#define SLOT0_CARD_X 30.7
#define SLOT0_CARD_Y 19.9
#define SLOT1_CARD_X 175
#define SLOT1_CARD_Y 19.9
#define SLOT_WIDTH 108.3
#define SLOT_HEIGHT 152.1

#define BUFFER_SIZE 512

// RFIDを確認する間隔(ms)。タッチは毎ループ確認するので、この値はタッチ反応に影響しない
#define RFID_POLL_INTERVAL_MS 150

#define UID_01 "534109EA"
#define UID_02 "034E405B"
#define UID_03 "E3B800EA"
#define UID_04 "D35302EA"
#define UID_05 "D37620DB"
#define UID_06 "532005EA"
#define UID_07 "B3AD00EA"
#define UID_08 "03E309EA"
#define UID_09 "830F695B"
#define UID_10 "2387E0E9"

#define UID_11 "E33FAC16"
#define UID_12 "D33B8916"
#define UID_13 "03059F16"
#define UID_14 "6304B716"
#define UID_15 "A3C5DB16"
#define UID_16 "4342D816"
#define UID_17 "139FD216"
#define UID_18 "E3D6A416"
#define UID_19 "A3729916"
#define UID_20 "E3978116"

LGFX_Button button;

ClosedCube::Wired::TCA9548A tca;

MFRC522_I2C mfrc522(RFID_ADDRESS, -1);  // 0x28: I2C address of Unit RFID / RFID2; -1: reset pin (not connected)

M5ModuleAudio device;
// ES8388 es8388(&Wire, SYS_I2C_SDA_PIN, SYS_I2C_SCL_PIN);

String cardPresent[2] = {"", ""};

// String playSoundFile[2] = {"", ""};
char playSoundFile[2][128] = {"", ""};

volatile bool isPlaying = false;  // 音声タスクと共有するので volatile
bool isPrevPlaying = false;       // 前回のRFID確認時点の isBusy() の値
bool isWon = false;

unsigned long lastRfidPoll = 0;

// 再生中、または再生要求を受け付けて音声タスクが開始するのを待っている状態
// (playSound() 直後は isPlaying がまだ false なので、これで判定する)
inline bool isBusy() {
  return isPlaying || ((volatile const char*)playSoundFile[0])[0] != '\0';
}

// ===== スロット画像の描画キャッシュ =====
// 同じ画像をSDから読んでデコードし直すのを避けるため、現在の表示状態を覚えておく
enum SlotImg { IMG_UNKNOWN = -1, IMG_OFF = 0, IMG_ON = 1, IMG_PLAYING = 2 };
int slotImg[2] = {IMG_UNKNOWN, IMG_UNKNOWN};

void drawSlot(int ch, int img) {
  if (slotImg[ch] == img) return;  // すでに同じ画像なら何もしない
  const char* path = (img == IMG_ON)      ? "/ON.jpg"
                   : (img == IMG_PLAYING) ? "/ON_Playing.jpg"
                                          : "/OFF.jpg";
  int x = (ch == 0) ? SLOT0_CARD_X : SLOT1_CARD_X;
  int y = (ch == 0) ? SLOT0_CARD_Y : SLOT1_CARD_Y;
  M5.Lcd.drawJpgFile(SD, path, x, y);
  slotImg[ch] = img;
}

// 全画面を描き直す（スロット部分も上書きされるのでキャッシュを無効化）
void drawFullScreen(const char* path) {
  M5.Lcd.drawJpgFile(SD, path, 0, 0);
  slotImg[0] = IMG_UNKNOWN;
  slotImg[1] = IMG_UNKNOWN;
}

// UID_01〜UID_20 を配列で管理（インデックス0〜9がセット1、10〜19がセット2）
const char* allUIDs[] = {
  UID_01, UID_02, UID_03, UID_04, UID_05,
  UID_06, UID_07, UID_08, UID_09, UID_10,
  UID_11, UID_12, UID_13, UID_14, UID_15,
  UID_16, UID_17, UID_18, UID_19, UID_20,
};

// 音声ファイル（セット1・セット2それぞれ5種類）
const char* soundFilesSet1[] = {
  "/piano2_1do_s16le.raw",
  "/piano2_2re_s16le.raw",
  "/piano2_3mi_s16le.raw",
  "/piano2_4fa_s16le.raw",
  "/piano2_5so_s16le.raw",
};
const char* soundFilesSet2[] = {
  "/stem5_1.raw",
  "/stem5_2.raw",
  "/stem5_3.raw",
  "/stem5_4.raw",
  "/stem5_5.raw",
};

// UID_01〜10 に割り当てる音声インデックス（0〜4）
int set1SoundIndex[10];
// UID_11〜20 に割り当てる音声インデックス（0〜4）
int set2SoundIndex[10];

// 各UIDに割り当てる「番号」(0〜4)
// UID_01〜05  : pairIndex[0〜4]
// UID_06〜10  : pairIndex[5〜9]  （UID_01〜05のペア、同じ値）
// UID_11〜15  : pairIndex[10〜14]
// UID_16〜20  : pairIndex[15〜19]（UID_11〜15のペア、同じ値）
int pairIndex[20] = {
  0,1,2,3,4, 0,1,2,3,4,
  0,1,2,3,4, 0,1,2,3,4,
};

// セット1の番号→音源インデックスのマッピング（シャッフルで変わる）
int set1SoundMap[5] = {0,1,2,3,4};
// セット2の番号→音源インデックスのマッピング（シャッフルで変わる）
int set2SoundMap[5] = {0,1,2,3,4};

void device_init(){
  if (!device.begin(Wire1)) {
    while (1) {
      Serial.println("Module Audio not found");
      delay(1000);
    }
  }
  device.setHPMode(AUDIO_HPMODE_NATIONAL);
  // device.setMICStatus(AUDIO_MIC_OPEN);
  device.setRGBBrightness(100);
  Serial.printf("getHPMode:%d\n", device.getHPMode());
  device.setRGBLED(0, 0xFFFFFF); // 白 0:本体左側
  device.setRGBLED(1, 0xFF0000); // 赤 1:本体中央
  device.setRGBLED(2, 0x00FF00); // 緑 2:本体右側

  Serial.println("Read Reg ES8388 :");
  device.setMicAdcVolume(100);
  // device.setSpeakerVolume(40);
  device.setSpeakerVolume(100);
  device.setSpeakerOutput(DAC_OUTPUT_OUT1);
  device.setBitsSample(ES_MODULE_ADC, BIT_LENGTH_16BITS);
  device.setSampleRate(SAMPLE_RATE_44K); 
  
  uint8_t *reg = device.readAllReg();
  if (reg != nullptr) {
    for (uint8_t i = 0; i < 53; i++) {
      Serial.printf("Reg-%02d = 0x%02x\r\n", i, reg[i]);
    }
  }
}

void setup() {
  auto cfg = M5.config(); 
  cfg.serial_baudrate = 115200;
  M5.begin(cfg);
  Serial.begin(115200);
  Wire.setPins(PIN_SDA, PIN_SCL);
  Wire.begin();
  // //mfrc522.PCD_Init();

  //Audioモジュールの初期化
  device_init();

  // SDカードの初期化
  if (!SD.begin(GPIO_NUM_4)) {
    Serial.println("SD card failed");
    return;
  }

  //I2Cハブ対応
  Wire.setClock(100000);
  tca.address(PaHub_I2C_ADDRESS);
  for (uint8_t t = 0; t < RFID_READER_COUNT; t++) {
      tcaselect(t);
      Wire.beginTransmission(RFID_ADDRESS);
      if (Wire.endTransmission() == 0) {
          mfrc522.PCD_Init();          // RFID初期化
      }
  }
  delay(500);

  // 初期画面
  drawFullScreen("/OFF_OFF.jpg");

  // ボタン
  int w = M5.Lcd.width();
  int h = M5.Lcd.height();
  button.initButton(&M5.Lcd, w / 2, h / 6 * 5 + 5, 200, 50, TFT_BLUE, TFT_GRAY, TFT_WHITE, "OPEN", 4, 4);
  button.drawButton();

  // 音声を再生するスレッドを起動
  xTaskCreatePinnedToCore(taskPlaySound, "taskPlaySound", 4096, NULL, 3, NULL, 0); 

  randomSeed(esp_random());
  initSoundIndex();

}

void tcaselect(uint8_t i) {
    if (i >= RFID_READER_COUNT) return;
    Wire.beginTransmission(PaHub_I2C_ADDRESS);
    Wire.write(1 << i); // これを呼ぶことでmfrc522が参照するリーダーを切り替える
    Wire.endTransmission();
}

bool parseWavHeader(File &file, WavHeader &header) {
    uint8_t buf[44];
    if (file.read(buf, 44) != 44) return false;

    // "RIFF" と "WAVE" チェック
    if (buf[0] != 'R' || buf[1] != 'I' || buf[2] != 'F' || buf[3] != 'F') return false;
    if (buf[8] != 'W' || buf[9] != 'A' || buf[10] != 'V' || buf[11] != 'E') return false;

    header.numChannels  = buf[22] | (buf[23] << 8);
    header.sampleRate   = buf[24] | (buf[25] << 8) | (buf[26] << 16) | (buf[27] << 24);
    header.bitsPerSample = buf[34] | (buf[35] << 8);
    header.dataSize     = buf[40] | (buf[41] << 8) | (buf[42] << 16) | (buf[43] << 24);

    return true;
}

void playRawFromSD(const char *path) {
  File file = SD.open(path);
  if (!file) {
      Serial.println("ファイルを開けません");
      return;
  }

  const size_t bufSize = 4096;
  uint8_t *buf = (uint8_t *)malloc(bufSize);
  if (!buf) {
    Serial.println("メモリ確保失敗");
    file.close();
    return;
  }

  isPlaying = true;

  size_t remaining = file.size();
  while (remaining > 0) {
    if (!isPlaying) break;  // 停止された場合

    size_t toRead = min((size_t)bufSize, remaining);
    size_t bytesRead = file.read(buf, toRead);

    Serial.printf("toRead: %zu, bytesRead: %zu\n", toRead, bytesRead);

    // // while (M5.Speaker.isPlaying()) delay(1); // バッファが空くまで待つ
    // M5.Speaker.playRaw((const int16_t *)buf, bytesRead / 2,
    //                   44100, false, 1, 0);

    // Audioモジュールで出力
    device.play(buf, bytesRead);

    remaining -= bytesRead;
  }

  isPlaying = false;

  free(buf);
  file.close();
  Serial.println("再生完了");
}


bool isCardStillPresent() {
  // Serial.printf("isCardStillPresent\n");
  
  // WAKEUPコマンドでカードに応答を求める
  byte bufferATQA[2];
  byte bufferSize = sizeof(bufferATQA);
  mfrc522.PCD_WriteRegister(mfrc522.TxModeReg, 0x00);
  mfrc522.PCD_WriteRegister(mfrc522.RxModeReg, 0x00);
  mfrc522.PCD_WriteRegister(mfrc522.ModWidthReg, 0x26);

  auto result = mfrc522.PICC_WakeupA(bufferATQA, &bufferSize);
  if (result == MFRC522_I2C::STATUS_OK || result == MFRC522_I2C::STATUS_COLLISION) {
      // カードあり → 再度HALTしておく
      mfrc522.PICC_HaltA();
      return true;
  }
  return false;
}

void mix_and_play(const char (*filenames)[128]) {
    const size_t n_files = 2;

    File files[n_files];
    for (int i = 0; i < n_files; i++) {
        Serial.printf("%s\n", filenames[i]);
        files[i] = SD.open(filenames[i], FILE_READ);
        if (!files[i]) {
            Serial.println("open failed");
            return;
        }
    }

    isPlaying = true;

    uint8_t *buf_a = (uint8_t *)malloc(BUFFER_SIZE);
    uint8_t *buf_b = (uint8_t *)malloc(BUFFER_SIZE);
    int16_t *out = (int16_t *)malloc(BUFFER_SIZE);

    while (true) {
        size_t len_a = files[0].read(buf_a, BUFFER_SIZE);
        size_t len_b = files[1].read(buf_b, BUFFER_SIZE);

        if (len_a == 0 && len_b == 0) break;
        if (!isPlaying) break;

        size_t mix_len = max(len_a, len_b);

        // 短い方の残りを無音で埋める
        if (len_a < mix_len) memset(buf_a + len_a, 0, mix_len - len_a);
        if (len_b < mix_len) memset(buf_b + len_b, 0, mix_len - len_b);

        int16_t *a = (int16_t *)buf_a;
        int16_t *b = (int16_t *)buf_b;

        for (size_t j = 0; j < mix_len / 2; j++) {
            // 重ねて音割れがしないように音源のほうを修正、これにより割り算は不要
            // out[j] = a[j] / n_files + b[j] / n_files;
            out[j] = a[j] + b[j];
        }

        device.play((uint8_t *)out, mix_len);
    }

    isPlaying = false;

    for (int i = 0; i < n_files; i++) files[i].close();
    free(buf_a);
    free(buf_b);
    free(out);
}

void array_to_string(byte array[], unsigned int len, char buffer[])
{
  for (unsigned int i = 0; i < len; i++)
  {
    byte nib1 = (array[i] >> 4) & 0x0F;
    byte nib2 = (array[i] >> 0) & 0x0F;
    buffer[i * 2 + 0] = nib1  < 0xA ? '0' + nib1  : 'A' + nib1  - 0xA;
    buffer[i * 2 + 1] = nib2  < 0xA ? '0' + nib2  : 'A' + nib2  - 0xA;
  }
  buffer[len * 2] = '\0';
}

void playSound(const char* soundFile){
  // 再生対象ファイルがあった場合
  // すでに再生中の場合はストップする
  if (isPlaying){
    isPlaying = false;
  }

  // taskPlaySoundで処理を行うために音声ファイルをセットする
  strncpy(playSoundFile[0], soundFile, 128);
}

void playSoundMix(const char* soundFiles[]){
  // 再生対象ファイルがあった場合
  // すでに再生中の場合はストップする
  if (isPlaying){
    isPlaying = false;
  }
  // taskPlaySoundで処理を行うために音声ファイル(合成用)をセットする
  strncpy(playSoundFile[1], soundFiles[1], 128);
  strncpy(playSoundFile[0], soundFiles[0], 128);
}

void taskPlaySound(void *parameter){
  while (1) {
    if (playSoundFile[0][0] != '\0'){
      if (playSoundFile[1][0] != '\0'){
        mix_and_play(playSoundFile);
      }else{
        // 再生する
        playRawFromSD(playSoundFile[0]);
      }

      Serial.printf("0 %s\n", playSoundFile[0]);
      Serial.printf("1 %s\n", playSoundFile[1]);

      // 再生終了時は再生ファイルをクリア
      playSoundFile[1][0] = '\0';
      playSoundFile[0][0] = '\0';
    }

    // 再生要求から再生開始までの遅延を小さくする (100ms → 10ms)
    delay(10);
  }
}

bool checkAndSetSlot(int channel){
  bool changeState = false;

  tcaselect(channel);

  const int otherChannel = (channel == 0) ? 1 : 0;

  // Serial.printf("cardPresent[%d]=%d\n", channel, cardPresent[channel]);

  if (isWon && !isBusy()){
    // 前回Winで音楽再生中ではない場合の背景設定
    drawFullScreen("/OFF_OFF.jpg");
    isWon = false;
  }

  // PICC: Proximity Integrated Circuit Card
  if (cardPresent[channel]=="" && mfrc522.PICC_IsNewCardPresent() && mfrc522.PICC_ReadCardSerial()) {
    // 新しいカードがタッチされた
    Serial.printf("New Card Found! Channel[%d]\n", channel);

    uint8_t piccType = mfrc522.PICC_GetType(mfrc522.uid.sak);
    Serial.print(F("PICC type: "));
    Serial.println(mfrc522.PICC_GetTypeName(piccType));

    // Check if the tag / card is of type MIFARE Classic
    if (piccType != MFRC522_I2C::PICC_TYPE_MIFARE_MINI
        && piccType != MFRC522_I2C::PICC_TYPE_MIFARE_1K
        && piccType != MFRC522_I2C::PICC_TYPE_MIFARE_4K) {
      Serial.println(F("This tag / card is not of type MIFARE Classic.\n"));
      delay(500);
      // 画面更新:カードOFF
      drawSlot(channel, IMG_OFF);
      return false;
    }
    
    // Output the stored UID data
    char uidCard[32] = "";
    array_to_string(mfrc522.uid.uidByte, 4, uidCard); //Insert (byte array, length, char array for output)
    Serial.println(uidCard); //Print the output uid string

    // セット音を鳴らす(非同期)
    playSound("/system42_s16le.raw");
    //playRawFromSD("/system42_s16le.raw");
    // 画面更新:カードON
    drawSlot(channel, IMG_ON);

    // HALT状態にする⇒同じカードが当たり続けているときにPICC_IsNewCardPresentはFalseになり続ける
    mfrc522.PICC_HaltA();
    cardPresent[channel] = uidCard;
    changeState = true;

  }else if(cardPresent[channel] != ""){
    if (!isCardStillPresent()){
      // チャンネル番号：channel のところにタッチされていない

      // カードが外されたら音が再生中の時は止める
      if (isPlaying){
        Serial.println("Plaing ... Stop!");
        isPlaying = false;
      }

      // 画面更新:カードOFF
      drawSlot(channel, IMG_OFF);
      // 別のスロットについても表示を変更 (カードのリリースによってサウンドが止められたときの音符表示のリセット)
      drawSlot(otherChannel, (cardPresent[otherChannel] != "") ? IMG_ON : IMG_OFF);
      
      cardPresent[channel] = "";
      changeState = true;
    }else{
      // カードが存在している
      if (!isBusy()){
        // 音が再生中ではない
        // (drawSlot は表示が変わるときだけSDから読むので、毎回呼んでもよい)
        drawSlot(channel, IMG_ON);

        if (isPrevPlaying){
          // 音が終了したタイミングの時
          changeState = true;
          Serial.printf("channel[%d]\n", channel);
        }
      }
    }
  }
  return changeState;
}

void initSoundIndex() {
  // 各セット10枚に0〜4を2枚ずつ順番に割り当て（初期値）
  for (int i = 0; i < 10; i++) {
    set1SoundIndex[i] = i % 5;
    set2SoundIndex[i] = i % 5;
  }
}

// ===== 追加: シャッフル処理 =====
void shuffleUIDs() {
  // セット1: 10枚に0〜4を2枚ずつ一括シャッフル
  int pool1[10] = {0,1,2,3,4, 0,1,2,3,4};
  for (int i = 9; i > 0; i--) {
    int j = random(i + 1);
    int tmp = pool1[i]; pool1[i] = pool1[j]; pool1[j] = tmp;
  }
  for (int i = 0; i < 10; i++) set1SoundIndex[i] = pool1[i];

  // セット2: 10枚に0〜4を2枚ずつ一括シャッフル
  int pool2[10] = {0,1,2,3,4, 0,1,2,3,4};
  for (int i = 9; i > 0; i--) {
    int j = random(i + 1);
    int tmp = pool2[i]; pool2[i] = pool2[j]; pool2[j] = tmp;
  }
  for (int i = 0; i < 10; i++) set2SoundIndex[i] = pool2[i];

  Serial.println("Shuffled!");
  for (int i = 0; i < 10; i++) {
    Serial.printf("UID[%02d] -> sound:%s\n", i+1, soundFilesSet1[set1SoundIndex[i]]);
  }
  for (int i = 0; i < 10; i++) {
    Serial.printf("UID[%02d] -> sound:%s\n", i+11, soundFilesSet2[set2SoundIndex[i]]);
  }
}

// ===== 追加: シャッフル確認ダイアログ =====

LGFX_Button dlgOk;
LGFX_Button dlgCancel;

void showShuffleDialog() {
  // ダイアログ背景
  int dw = 240, dh = 120;
  int dx = (M5.Lcd.width()  - dw) / 2;
  int dy = (M5.Lcd.height() - dh) / 2;

  M5.Lcd.fillRoundRect(dx, dy, dw, dh, 8, TFT_DARKGREY);
  M5.Lcd.drawRoundRect(dx, dy, dw, dh, 8, TFT_WHITE);

  M5.Lcd.setTextColor(TFT_WHITE, TFT_DARKGREY);
  M5.Lcd.setTextSize(2);
  M5.Lcd.setCursor(dx + 20, dy + 18);
  M5.Lcd.print("shuffle?");

  // ボタン配置
  dlgOk.initButton(&M5.Lcd,
    dx + dw/2 - 60, dy + dh - 28,
    80, 36, TFT_GREEN, TFT_GREEN, TFT_BLACK, "OK", 2, 2);
  dlgCancel.initButton(&M5.Lcd,
    dx + dw/2 + 60, dy + dh - 28,
    80, 36, TFT_RED, TFT_RED, TFT_WHITE, "CANCEL", 2, 2);
  dlgOk.drawButton();
  dlgCancel.drawButton();

  // タッチ待ちループ
  while (true) {
    M5.update();
    auto t = M5.Touch.getDetail();
    if (t.wasPressed()) {
      if (dlgOk.contains(t.x, t.y)) {
        // OKが押された
        shuffleUIDs();
        break;
      }
      if (dlgCancel.contains(t.x, t.y)) {
        // キャンセル
        break;
      }
    }
    // 短いタップを取りこぼさないよう、ポーリング間隔を短くする (50ms → 10ms)
    delay(10);
  }

  // ダイアログを閉じる（画面を再描画）
  // カードの状態に応じて背景を戻す
  drawFullScreen(isWon ? "/Win.jpg" : "/OFF_OFF.jpg");
  // 各スロットの表示を現在の状態で再描画
  drawSlot(0, (cardPresent[0] != "") ? IMG_ON : IMG_OFF);
  drawSlot(1, (cardPresent[1] != "") ? IMG_ON : IMG_OFF);
  button.drawButton();
}

// ===== 画面タッチ処理（毎ループ呼ぶ） =====
void handleTouch() {
  // 音が鳴っている間、またはカードが1枚もセットされていない間はタッチを処理しない
  if (isBusy()) return;
  if (cardPresent[0] == "" && cardPresent[1] == "") return;

  auto touchDetail = M5.Touch.getDetail();
  if (!touchDetail.wasPressed()) return;

  // 画面がタッチされていたとき
  if (cardPresent[0] != "" && cardPresent[1] != ""){
    // カードが両方セットされている場合に、OPENボタンのタッチ判定
    if (button.contains(touchDetail.x, touchDetail.y)){
      // ボタンが押された
      Serial.println("open button pressed");

      button.setFillColor(TFT_GRAY);
      button.setTextColor(TFT_WHITE);
      button.drawButton();

      // 画面更新:カードPlaying
      drawSlot(0, IMG_PLAYING);
      drawSlot(1, IMG_PLAYING);

      Serial.printf("cardPresent[0]=%s, soundIndex=%d\n", cardPresent[0].c_str(), getSoundIndexByUID(cardPresent[0]));
      Serial.printf("cardPresent[1]=%s, soundIndex=%d\n", cardPresent[1].c_str(), getSoundIndexByUID(cardPresent[1]));
      if (getSoundIndexByUID(cardPresent[0]) == getSoundIndexByUID(cardPresent[1])) {
        // 画面更新:WIN
        drawFullScreen("/Win.jpg");
        isWon = true;
        //音声再生（非同期）
        playSound(getSoundByUID(cardPresent[0]));
      } else {
        //音声を合成して再生
        const char* filenames[] = {getSoundByUID(cardPresent[0]), getSoundByUID(cardPresent[1])};
        playSoundMix(filenames);
      }
      return;
    }
  }

  if (cardPresent[0] != ""){
    // スロット0がセットされている場合に、カードのタッチ判定
    if (touchDetail.x >= SLOT0_CARD_X && touchDetail.x <= SLOT0_CARD_X + SLOT_WIDTH &&
        touchDetail.y >= SLOT0_CARD_Y && touchDetail.y <= SLOT0_CARD_Y + SLOT_HEIGHT){
      Serial.println("SLOT0 card pressed");
      // 画面更新:カードPlaying
      drawSlot(0, IMG_PLAYING);
      // 音を鳴らす
      playSound(getSoundByUID(cardPresent[0]));
      return;
    }
  }
  if (cardPresent[1] != ""){
    // スロット1がセットされている場合に、カードのタッチ判定
    if (touchDetail.x >= SLOT1_CARD_X && touchDetail.x <= SLOT1_CARD_X + SLOT_WIDTH &&
        touchDetail.y >= SLOT1_CARD_Y && touchDetail.y <= SLOT1_CARD_Y + SLOT_HEIGHT){
      Serial.println("SLOT1 card pressed");
      // 画面更新:カードPlaying
      drawSlot(1, IMG_PLAYING);
      // 音を鳴らす
      playSound(getSoundByUID(cardPresent[1]));
    }
  }
}

// ===== RFID確認処理（一定間隔で呼ぶ） =====
void pollRfid() {
  // 各スロットにおいてカードのタッチ状況を確認して表示設定
  bool changeState0 = checkAndSetSlot(0);
  bool changeState1 = checkAndSetSlot(1);
  bool changeState = (changeState0 || changeState1);

  // ステータス変更時にはボタンの色を変更
  if (changeState){
    if (cardPresent[0] != "" && cardPresent[1] != ""){
      button.setFillColor(TFT_GREEN);
      button.setTextColor(TFT_BLACK);
    }else{
      button.setFillColor(TFT_GRAY);
      button.setTextColor(TFT_WHITE);
    }
    button.drawButton();
  }

  isPrevPlaying = isBusy();
}

void loop() {
  M5.update();

  if (M5.BtnA.wasPressed()) {
    showShuffleDialog();
    M5.update();
  }

  // タッチは毎ループ(約5ms周期)で確認する
  handleTouch();

  // RFIDは一定間隔でだけ確認する
  if (millis() - lastRfidPoll >= RFID_POLL_INTERVAL_MS) {
    pollRfid();
    lastRfidPoll = millis();
  }

  delay(5);
}

char* getSoundByUID(String uid) {
  for (int i = 0; i < 10; i++) {
    if (uid == allUIDs[i])    return (char*)soundFilesSet1[set1SoundIndex[i]];
    if (uid == allUIDs[i+10]) return (char*)soundFilesSet2[set2SoundIndex[i]];
  }
  return (char*)"";
}

int getSoundIndexByUID(String uid) {
  for (int i = 0; i < 10; i++) {
    if (uid == allUIDs[i])    return set1SoundIndex[i];
    if (uid == allUIDs[i+10]) return set2SoundIndex[i];
  }
  return -1;
}