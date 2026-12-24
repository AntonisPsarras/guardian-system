#include "guardian_rfid.h"
#include "crc_a.h"

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include "esp_idf_version.h"
#include "esp_random.h"
// ESP-IDF 6 ships mbedTLS 4, which removed the mbedtls_md_hmac_* functions.
// PSA Crypto replaces them, and IDF 6 initialises it before app_main.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define GUARDIAN_HMAC_PSA
#include "psa/crypto.h"
#else
#include "mbedtls/md.h"
#endif

#include <cstdlib>
#include <cstring>

namespace esphome {
namespace guardian_rfid {

static const char *const TAG = "guardian_rfid";

// MFRC522 registers (datasheet addresses, not the SPI-shifted form).
static const uint8_t REG_COMMAND = 0x01;
static const uint8_t REG_COM_IRQ = 0x04;
static const uint8_t REG_ERROR = 0x06;
static const uint8_t REG_STATUS2 = 0x08;
static const uint8_t REG_FIFO_DATA = 0x09;
static const uint8_t REG_FIFO_LEVEL = 0x0A;
static const uint8_t REG_CONTROL = 0x0C;
static const uint8_t REG_BIT_FRAMING = 0x0D;
static const uint8_t REG_COLL = 0x0E;
static const uint8_t REG_MODE = 0x11;
static const uint8_t REG_TX_MODE = 0x12;
static const uint8_t REG_RX_MODE = 0x13;
static const uint8_t REG_TX_CONTROL = 0x14;
static const uint8_t REG_TX_ASK = 0x15;
static const uint8_t REG_RX_SEL = 0x17;
static const uint8_t REG_RX_THRESHOLD = 0x18;
static const uint8_t REG_MOD_WIDTH = 0x24;
static const uint8_t REG_RF_CFG = 0x26;
static const uint8_t REG_GSN = 0x27;
static const uint8_t REG_CW_GSP = 0x28;
static const uint8_t REG_T_MODE = 0x2A;
static const uint8_t REG_T_PRESCALER = 0x2B;
static const uint8_t REG_T_RELOAD_H = 0x2C;
static const uint8_t REG_T_RELOAD_L = 0x2D;
static const uint8_t REG_VERSION = 0x37;

static const uint8_t PCD_IDLE = 0x00;
static const uint8_t PCD_TRANSCEIVE = 0x0C;
static const uint8_t PCD_MF_AUTHENT = 0x0E;
static const uint8_t PCD_SOFT_RESET = 0x0F;

static const uint8_t PICC_REQA = 0x26;
static const uint8_t PICC_WUPA = 0x52;
static const uint8_t PICC_SEL_CL1 = 0x93;
static const uint8_t PICC_SEL_CL2 = 0x95;
static const uint8_t PICC_HLTA = 0x50;
static const uint8_t PICC_READ = 0x30;
static const uint8_t PICC_MF_WRITE = 0xA0;
static const uint8_t PICC_UL_WRITE = 0xA2;
static const uint8_t PICC_GET_VERSION = 0x60;  // same byte as MF AUTH Key A; NTAG Transceive only
static const uint8_t PICC_MF_AUTH_A = 0x60;
static const uint8_t PICC_MF_AUTH_B = 0x61;
static const uint8_t PICC_PWD_AUTH = 0x1B;

static const uint8_t PAGE_MAGIC = 4;
static const char MAGIC[4] = {'G', 'D', 'N', '1'};
static const uint8_t PAYLOAD_VERSION = 1;
// Sector 0 is UID/manufacturer. GDN1 lives in sector 1 data blocks 4-6; the
// trailer is block 7 and holds Key A, the access bytes, and Key B.
static const uint8_t CLASSIC_BLOCK0 = 4;
static const uint8_t CLASSIC_TRAILER = 7;
static const uint8_t CLASSIC_TRANSPORT_KEY[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
// Transport access bytes + GPB, reused verbatim when the keys are replaced.
// All three data blocks stay at 000 (read/write with either key). See the
// class comment: only the KEYS become secret. Recomputing access bits is the
// one write here that can brick a sector for good, and with both keys derived
// from the master key it would add nothing.
static const uint8_t CLASSIC_ACCESS_BYTES[4] = {0xFF, 0x07, 0x80, 0x69};
// Consecutive frame-level failures tolerated on one tag before the driver
// stops retrying silently and reports a verdict - and the least time they must
// span. Tries are cheap now that several fit in one poll; a person still needs
// the same second to settle a key against the cover.
static const uint8_t MAX_TRANSIENT_RETRIES = 3;
static const uint32_t LINK_GIVE_UP_MS = 1000;
// The same pair for a PICC that answers WUPA and never completes SELECT.
static const uint8_t SELECT_FAIL_REPORT_AT = 6;
static const uint32_t SELECT_FAIL_REPORT_MS = 1250;
// ATQA is complete within half a millisecond of WUPA and an accepted HLTA is
// answered with silence, so neither is worth the 25 ms timer. Waiting it out on
// every empty poll is what limited this reader to one try.
static const uint8_t SHORT_WAIT_MS = 3;
// Field on, then this long before the first WUPA. ISO 14443-3 asks for 5 ms;
// some NTAG213 clones need more. Waited in the scheduler, not in delay(): the
// portal shares its loop with a 20 ms motion sampler.
static const uint32_t FIELD_SETTLE_MS = 10;
// Card gone after presence_timeout. The published-UID latch needs twice that: a
// HALT/WUPA glitch used to look like a lift, then the still-present tag was
// rotated a second time.
static const uint8_t MIN_DROP_MISSES = 2;
// Resets of the PCD within ten minutes before the extra transmitter drive is
// blamed for them and given up until the next boot.
static const uint8_t MAX_PCD_RESETS = 3;
static const uint32_t PCD_RESET_WINDOW_MS = 600000;
static const char *const POLL_TIMER = "guardian_poll";
// RFCfgReg: RxGain is bits 6:4, bits 3:0 are reserved and keep their reset
// value. Reset is 0x48, i.e. RxGain 100 = 33 dB. CWGsPReg resets to 0x20.
static const uint8_t RF_CFG_GAIN_MASK = 0x70;
static const uint8_t RX_GAIN_RESET = 4;
static const uint8_t CW_GSP_MASK = 0x3F;
static const uint8_t CW_GSP_RESET = 0x20;
// GsNReg: CWGsN in bits 7:4, ModGsN in bits 3:0. Resets to 0x88.
static const uint8_t CW_GSN_MASK = 0xF0;
static const uint8_t CW_GSN_RESET = 0x08;
// RxThresholdReg: MinLevel in bits 7:4, the weakest signal the bit decoder will
// look at, and CollLevel in bits 2:0. Resets to 0x84.
static const uint8_t RX_THRESHOLD_RESET = 0x84;
static const uint8_t RX_GAIN_DB[8] = {18, 23, 18, 23, 33, 38, 43, 48};

static bool picc_ack_ok(const uint8_t *recv, uint8_t recv_len) {
  if (recv_len >= 1 && ((recv[0] & 0x0A) == 0x0A || (recv[0] & 0xA0) == 0xA0))
    return true;
  return recv_len == 0;  // some clones ACK as empty
}

static std::string to_hex(const uint8_t *data, size_t n) {
  static const char *const kHex = "0123456789abcdef";
  std::string out;
  out.resize(n * 2);
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = kHex[data[i] >> 4];
    out[i * 2 + 1] = kHex[data[i] & 0x0f];
  }
  return out;
}

static uint32_t be32(const uint8_t *p) {
  return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | (uint32_t) p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t) (v >> 24);
  p[1] = (uint8_t) (v >> 16);
  p[2] = (uint8_t) (v >> 8);
  p[3] = (uint8_t) v;
}

GuardianScanTrigger::GuardianScanTrigger(GuardianRfid *parent) {
  parent->add_on_scan_callback([this]() { this->trigger(); });
}
GuardianWriteBeginTrigger::GuardianWriteBeginTrigger(GuardianRfid *parent) {
  parent->add_on_write_begin_callback([this]() { this->trigger(); });
}
GuardianTagRemovedTrigger::GuardianTagRemovedTrigger(GuardianRfid *parent) {
  parent->add_on_tag_removed_callback([this]() { this->trigger(); });
}

void GuardianRfid::set_master_key_hex(const std::string &hex) {
  if (hex.size() != 64)
    return;
  for (size_t i = 0; i < 32; i++) {
    char byte[3] = {hex[i * 2], hex[i * 2 + 1], 0};
    this->master_key_[i] = (uint8_t) strtoul(byte, nullptr, 16);
  }
  this->have_key_ = true;
}

void GuardianRfid::setup() {
  this->pcd_soft_reset_();
  // CommandReg bit 4 is PowerDown. Stock rc522 waits until it clears (up to
  // a few 50 ms retries) before touching analog registers. A single delay(50)
  // can leave the PCD half-up; version then reads 0x00/0xFF and we mark_failed.
  uint32_t start = millis();
  while ((uint32_t) (millis() - start) < 150) {
    if ((this->pcd_read_(REG_COMMAND) & 0x10) == 0)
      break;
    delay(10);
  }
  delay(50);
  this->build_profiles_();
  this->pcd_init_();
  uint8_t ver = this->pcd_read_(REG_VERSION);
  ESP_LOGI(TAG, "MFRC522 version 0x%02X source=%s", ver, this->source_.c_str());
  if (ver == 0x00 || ver == 0xFF) {
    ESP_LOGE(TAG, "MFRC522 not responding on I2C");
    this->mark_failed();
    return;
  }
  // Read back, not echo the config: a range complaint starts with what the PCD
  // is actually running at. Only reaches USB serial at boot; dump_config below
  // repeats it whenever logs are attached over Wi-Fi.
  uint8_t rf = this->pcd_read_(REG_RF_CFG);
  uint8_t cw = this->pcd_read_(REG_CW_GSP);
  ESP_LOGI(TAG, "RFID front end source=%s rx_gain=%u dB (RFCfgReg=0x%02X) cw_conductance=0x%02X (%s)",
           this->source_.c_str(), (unsigned) RX_GAIN_DB[(rf & RF_CFG_GAIN_MASK) >> 4], rf, cw,
           this->has_cw_conductance_ ? "set" : "chip default");
  if (!this->rf_config_ok_()) {
    ESP_LOGE(TAG, "RFID rx_gain %u dB / cw_conductance did not stick (RFCfgReg=0x%02X CWGsPReg=0x%02X)",
             (unsigned) RX_GAIN_DB[this->rx_gain_], rf, cw);
    return;
  }
  // At the reset values a PCD reset is invisible and costs nothing, so the
  // portal (33 dB, transmitter untouched) does no extra I2C on its shared IMU bus.
  this->rf_check_ = this->rf_sweep_ || this->rx_gain_ != RX_GAIN_RESET || this->drive_p_() != CW_GSP_RESET ||
                    this->drive_n_() != CW_GSN_RESET;
}

void GuardianRfid::dump_config() {
  ESP_LOGCONFIG(TAG, "Guardian RFID authenticator:");
  ESP_LOGCONFIG(TAG, "  Source: %s", this->source_.c_str());
  LOG_I2C_DEVICE(this);
  LOG_UPDATE_INTERVAL(this);
  if (this->is_failed())
    return;
  uint8_t rf = this->pcd_read_(REG_RF_CFG);
  ESP_LOGCONFIG(TAG, "  RX gain: %u dB (RFCfgReg 0x%02X, configured %u dB)",
                (unsigned) RX_GAIN_DB[(rf & RF_CFG_GAIN_MASK) >> 4], rf, (unsigned) RX_GAIN_DB[this->rx_gain_]);
  ESP_LOGCONFIG(TAG, "  Transmitter drive: p=%u/63 n=%u/15%s", (unsigned) this->drive_p_(),
                (unsigned) this->drive_n_(), this->drive_reduced_ ? " (REDUCED after PCD resets)" : "");
  ESP_LOGCONFIG(TAG, "  Tries per poll: %u, receiver settings swept: %u, first try: %u dB / threshold 0x%02X",
                (unsigned) this->attempts_, (unsigned) this->profile_count_,
                (unsigned) RX_GAIN_DB[this->profiles_[this->best_profile_].gain],
                this->profiles_[this->best_profile_].threshold);
  ESP_LOGCONFIG(TAG, "  Presence timeout: %u ms", (unsigned) this->presence_timeout_ms_);
  ESP_LOGCONFIG(TAG, "  Since boot: %u WUPA answers, %u of them failed SELECT", (unsigned) this->wupa_answers_,
                (unsigned) this->select_fails_since_boot_);
}

void GuardianRfid::pcd_write_(uint8_t reg, uint8_t value) { this->write_byte(reg, value); }

void GuardianRfid::pcd_write_(uint8_t reg, const uint8_t *values, uint8_t count) {
  this->write_bytes(reg, values, count);
}

uint8_t GuardianRfid::pcd_read_(uint8_t reg) {
  uint8_t value = 0;
  this->read_byte(reg, &value);
  return value;
}

void GuardianRfid::pcd_read_(uint8_t reg, uint8_t *values, uint8_t count) {
  this->read_bytes(reg, values, count);
}

void GuardianRfid::pcd_set_bit_(uint8_t reg, uint8_t mask) {
  this->pcd_write_(reg, (uint8_t) (this->pcd_read_(reg) | mask));
}

void GuardianRfid::pcd_clear_bit_(uint8_t reg, uint8_t mask) {
  this->pcd_write_(reg, (uint8_t) (this->pcd_read_(reg) & ~mask));
}

void GuardianRfid::pcd_antenna_on_() {
  uint8_t v = this->pcd_read_(REG_TX_CONTROL);
  if ((v & 0x03) != 0x03)
    this->pcd_write_(REG_TX_CONTROL, (uint8_t) (v | 0x03));
}

void GuardianRfid::pcd_antenna_off_() {
  uint8_t v = this->pcd_read_(REG_TX_CONTROL);
  if (v & 0x03)
    this->pcd_write_(REG_TX_CONTROL, (uint8_t) (v & ~0x03));
}

void GuardianRfid::pcd_soft_reset_() { this->pcd_write_(REG_COMMAND, PCD_SOFT_RESET); }

void GuardianRfid::pcd_stop_crypto1_() {
  // miguelbalboa PCD_StopCrypto1: Classic MFAuthent leaves Status2Reg MFCrypto1On.
  this->pcd_clear_bit_(REG_STATUS2, 0x08);
}

void GuardianRfid::pcd_init_() {
  this->pcd_write_(REG_TX_MODE, 0x00);
  // RxNoErr: ignore <4-bit streams; RxIRq only when FIFO has data. CRC off, 106 kBd.
  this->pcd_write_(REG_RX_MODE, 0x08);
  this->pcd_write_(REG_MOD_WIDTH, 0x26);
  // UARTSel = internal analog (reset), RxWait = 8 bit-clocks (~75 µs), under ISO FDT.
  this->pcd_write_(REG_RX_SEL, 0x88);
  // TAuto, ~25 µs ticks, 1000 ticks = 25 ms timeout.
  this->pcd_write_(REG_T_MODE, 0x80);
  this->pcd_write_(REG_T_PRESCALER, 0xA9);
  this->pcd_write_(REG_T_RELOAD_H, 0x03);
  this->pcd_write_(REG_T_RELOAD_L, 0xE8);
  this->pcd_write_(REG_TX_ASK, 0x40);
  this->pcd_write_(REG_MODE, 0x3D);
  // Receiver gain is per reader now (rx_gain). The seventeenth pass left it at
  // the reset 33 dB because forcing 48 dB "made TX ringing look like a frame",
  // but that was with RxNoErr off and no RxWait. RxSelReg 0x88 and RxModeReg
  // 0x08 above are what keep ringing out of the FIFO now; DEPLOY.md
  // forty-ninth pass step 353 checks an idle doorbell stays quiet at 48 dB.
  this->pcd_apply_rf_();
  this->pcd_antenna_off_();
}

void GuardianRfid::write_masked_(uint8_t reg, uint8_t mask, uint8_t value) {
  uint8_t old = this->pcd_read_(reg);
  uint8_t want = (uint8_t) ((old & ~mask) | (value & mask));
  if (old != want)
    this->pcd_write_(reg, want);
}

uint8_t GuardianRfid::drive_p_() const {
  return this->has_cw_conductance_ && !this->drive_reduced_ ? this->cw_conductance_ : CW_GSP_RESET;
}

uint8_t GuardianRfid::drive_n_() const {
  return this->has_cw_n_conductance_ && !this->drive_reduced_ ? this->cw_n_conductance_ : CW_GSN_RESET;
}

void GuardianRfid::pcd_apply_rf_() {
  const RfProfile &p = this->profiles_[this->profile_];
  this->write_masked_(REG_RF_CFG, RF_CFG_GAIN_MASK, (uint8_t) (p.gain << 4));
  // Registers nobody configured are never written, so a reader without these
  // options runs on exactly the values it always did.
  if (this->rf_sweep_)
    this->pcd_write_(REG_RX_THRESHOLD, p.threshold);
  if (this->has_cw_conductance_)
    this->write_masked_(REG_CW_GSP, CW_GSP_MASK, this->drive_p_());
  if (this->has_cw_n_conductance_)
    this->write_masked_(REG_GSN, CW_GSN_MASK, (uint8_t) (this->drive_n_() << 4));
}

bool GuardianRfid::rf_config_ok_() {
  const RfProfile &p = this->profiles_[this->profile_];
  if (((this->pcd_read_(REG_RF_CFG) & RF_CFG_GAIN_MASK) >> 4) != p.gain)
    return false;
  if (this->rf_sweep_ && this->pcd_read_(REG_RX_THRESHOLD) != p.threshold)
    return false;
  if (this->has_cw_conductance_ && (this->pcd_read_(REG_CW_GSP) & CW_GSP_MASK) != this->drive_p_())
    return false;
  if (this->has_cw_n_conductance_ && (this->pcd_read_(REG_GSN) >> 4) != this->drive_n_())
    return false;
  return true;
}

// The first entry is what the YAML asks for. The others exist because there is
// no one right receiver setting for a card at the edge of the field: maximum
// gain also amplifies the noise, and a lower decoder threshold hears a fainter
// card and more of that noise with it. Which one wins depends on the card, the
// cover and where on it the key is held, so try them and keep what works.
void GuardianRfid::build_profiles_() {
  static const RfProfile kSweep[6] = {{7, 0x84}, {7, 0x54}, {6, 0x84}, {6, 0x54}, {5, 0x84}, {4, 0x84}};
  this->profiles_[0] = {this->rx_gain_, RX_THRESHOLD_RESET};
  this->profile_count_ = 1;
  this->profile_ = this->best_profile_ = this->sweep_cursor_ = 0;
  if (!this->rf_sweep_)
    return;
  for (const RfProfile &p : kSweep) {
    if (p.gain != this->rx_gain_ || p.threshold != RX_THRESHOLD_RESET)
      this->profiles_[this->profile_count_++] = p;
  }
  // Saved as the setting itself, not its position, so changing the list above
  // cannot turn an old choice into a different one.
  this->profile_pref_ = global_preferences->make_preference<RfProfile>(fnv1_hash("guardian_rfid_rx_" + this->source_));
  RfProfile saved{};
  if (!this->profile_pref_.load(&saved))
    return;
  for (uint8_t i = 0; i < this->profile_count_; i++) {
    if (this->profiles_[i].gain == saved.gain && this->profiles_[i].threshold == saved.threshold)
      this->profile_ = this->best_profile_ = i;
  }
}

void GuardianRfid::use_profile_(uint8_t index) {
  if (index == this->profile_ || index >= this->profile_count_)
    return;
  this->profile_ = index;
  const RfProfile &p = this->profiles_[index];
  this->write_masked_(REG_RF_CFG, RF_CFG_GAIN_MASK, (uint8_t) (p.gain << 4));
  this->pcd_write_(REG_RX_THRESHOLD, p.threshold);
}

// Every setting except the current favourite, in turn, carrying on across polls.
uint8_t GuardianRfid::next_profile_() {
  if (this->profile_count_ < 2)
    return this->best_profile_;
  do {
    this->sweep_cursor_ = (uint8_t) ((this->sweep_cursor_ + 1) % this->profile_count_);
  } while (this->sweep_cursor_ == this->best_profile_);
  return this->sweep_cursor_;
}

void GuardianRfid::note_pcd_reset_() {
  const uint32_t now = millis();
  if (this->pcd_resets_ == 0 || (uint32_t) (now - this->pcd_reset_ms_) > PCD_RESET_WINDOW_MS) {
    this->pcd_resets_ = 0;
    this->pcd_reset_ms_ = now;
  }
  this->pcd_resets_++;
  if (this->pcd_resets_ < MAX_PCD_RESETS || this->drive_reduced_ ||
      (!this->has_cw_conductance_ && !this->has_cw_n_conductance_))
    return;
  // Three resets in ten minutes is a rail that cannot carry the extra field.
  // A reader that works at normal range beats one that keeps restarting.
  this->drive_reduced_ = true;
  ESP_LOGW(TAG, "RFID PCD reset %u times, transmitter drive back to the chip default until reboot source=%s",
           (unsigned) this->pcd_resets_, this->source_.c_str());
}

bool GuardianRfid::pcd_crc_(const uint8_t *data, uint8_t len, uint8_t *out2) {
  crc_a(data, len, out2);
  return true;
}

bool GuardianRfid::check_crc_a_(const uint8_t *frame, uint8_t len) {
  // Anything shorter than one payload byte plus CRC_A is not a checkable frame.
  if (frame == nullptr || len < 3)
    return false;
  uint8_t want[2];
  if (!this->pcd_crc_(frame, (uint8_t) (len - 2), want))
    return false;
  // pcd_crc_ returns CRC_L then CRC_H, which is transmission order.
  return want[0] == frame[len - 2] && want[1] == frame[len - 1];
}

GuardianRfid::Status GuardianRfid::pcd_transceive_(const uint8_t *send, uint8_t send_len, uint8_t *recv,
                                                    uint8_t *recv_len, uint8_t tx_last_bits,
                                                    uint8_t max_wait_ms) {
  // Stock rc522 waits 1 ms between antenna-on and PCD commands; the same gap
  // covers ISO 14443 frame-delay before SELECT after REQA.
  delayMicroseconds(1000);

  this->pcd_write_(REG_COMMAND, PCD_IDLE);
  this->pcd_write_(REG_COM_IRQ, 0x7F);
  this->pcd_write_(REG_FIFO_LEVEL, 0x80);
  this->pcd_write_(REG_FIFO_DATA, send, send_len);
  this->pcd_write_(REG_BIT_FRAMING, tx_last_bits);
  this->pcd_write_(REG_COMMAND, PCD_TRANSCEIVE);
  this->pcd_set_bit_(REG_BIT_FRAMING, 0x80);

  uint32_t start = millis();
  // Stock await_transceive_ does not sample ComIrqReg for ≥2 ms after StartSend.
  // Immediate RxIRq with FIFOLevel=0 is a documented phantom (RxNoErr=0) and was
  // aborting SELECT after a real ATQA.
  while ((uint32_t) (millis() - start) < 2)
    delay(1);

  uint8_t n = 0;
  while ((uint32_t) (millis() - start) < max_wait_ms) {
    n = this->pcd_read_(REG_COM_IRQ);
    // RxIRq (0x20) / IdleIRq (0x10) win even if TimerIRq (0x01) is also set, but
    // only when the FIFO actually holds a frame. Checking the timer first dropped
    // a valid ATQA/SAK on the 25 ms edge.
    if (n & 0x30) {
      uint8_t err = this->pcd_read_(REG_ERROR);
      if (err & 0x1B) {
        // ProtocolErr=0x01, ParityErr=0x02, CollErr=0x08, BufferOvfl=0x10.
        //
        // CollErr used to be missing from this mask. Only one PICC is ever in
        // this field, so a collision here is not two cards - it is a marginally
        // coupled tag whose bit stream the PCD could not resolve, and the FIFO
        // then holds plausible-looking garbage. Accepting that was how a valid
        // NTAG's SAK could arrive reading like a MIFARE Classic SAK and send
        // the tag down a branch it cannot answer.
        this->pcd_write_(REG_COMMAND, PCD_IDLE);
        ESP_LOGD(TAG, "RFID xfer cmd=0x%02X error err=0x%02X irq=0x%02X", send[0], err, n);
        return (err & 0x08) ? ST_COLLISION : ST_ERROR;
      }
      uint8_t fifo = this->pcd_read_(REG_FIFO_LEVEL);
      if (fifo == 0) {
        uint8_t last_bits = (uint8_t) (this->pcd_read_(REG_CONTROL) & 0x07);
        ESP_LOGD(TAG, "RFID xfer cmd=0x%02X empty fifo irq=0x%02X err=0x%02X rxlast=%u", send[0], n, err,
                 (unsigned) last_bits);
        this->pcd_write_(REG_COM_IRQ, 0x20);  // clear RxIRq; stay in Transceive
        if (n & 0x01) {
          this->pcd_write_(REG_COMMAND, PCD_IDLE);
          ESP_LOGD(TAG, "RFID xfer cmd=0x%02X timeout(timer) irq=0x%02X", send[0], n);
          return ST_TIMEOUT;
        }
        delay(1);
        continue;
      }
      uint8_t cap = *recv_len;
      uint8_t scratch[18];
      uint8_t to_read = fifo > sizeof(scratch) ? (uint8_t) sizeof(scratch) : fifo;
      this->pcd_read_(REG_FIFO_DATA, scratch, to_read);
      uint8_t to_copy = to_read < cap ? to_read : cap;
      if (to_copy > 0 && recv != nullptr)
        memcpy(recv, scratch, to_copy);
      *recv_len = to_copy;
      this->pcd_write_(REG_COMMAND, PCD_IDLE);
      // Braced because ESP_LOGD compiles to nothing above DEBUG, which leaves
      // this `if` with an empty body and makes it the one -Wempty-body warning
      // in the whole build. The warning is harmless here and that is the
      // problem: the first time this firmware was ever compiled it produced
      // exactly one warning, and a build with one accepted warning is a build
      // where the second one is not noticed.
      if (send[0] != PICC_REQA && send[0] != PICC_WUPA) {
        ESP_LOGD(TAG, "RFID xfer cmd=0x%02X ok fifo=%u cap=%u copied=%u", send[0], (unsigned) fifo, (unsigned) cap,
                 (unsigned) to_copy);
      }
      return ST_OK;
    }
    if (n & 0x01) {
      this->pcd_write_(REG_COMMAND, PCD_IDLE);
      ESP_LOGD(TAG, "RFID xfer cmd=0x%02X timeout(timer) irq=0x%02X", send[0], n);
      return ST_TIMEOUT;
    }
    delay(1);
  }
  this->pcd_write_(REG_COMMAND, PCD_IDLE);
  // TStopNow. Leaving early means the 25 ms timer is still counting, and its
  // interrupt would land in the next exchange as a timeout that never happened.
  this->pcd_write_(REG_CONTROL, 0x80);
  ESP_LOGD(TAG, "RFID xfer cmd=0x%02X timeout(loop) irq=0x%02X", send[0], n);
  return ST_TIMEOUT;
}

GuardianRfid::Status GuardianRfid::pcd_mf_authent_(uint8_t auth_cmd, uint8_t block, const uint8_t key[6]) {
  if (this->uid_len_ < 4)
    return ST_ERROR;

  uint8_t send[12];
  send[0] = auth_cmd;
  send[1] = block;
  memcpy(send + 2, key, 6);
  memcpy(send + 8, this->uid_ + this->uid_len_ - 4, 4);

  delayMicroseconds(1000);
  this->pcd_write_(REG_COMMAND, PCD_IDLE);
  this->pcd_write_(REG_COM_IRQ, 0x7F);
  this->pcd_write_(REG_FIFO_LEVEL, 0x80);
  this->pcd_write_(REG_FIFO_DATA, send, sizeof(send));
  this->pcd_write_(REG_BIT_FRAMING, 0x00);
  // MFAuthent starts itself. Do not set StartSend (BitFramingReg 0x80) — that
  // bit is Transceive-only. Do not reuse pcd_transceive_: AUTH completes on
  // IdleIRq with no FIFO frame; RxIRq+empty must not be treated as terminal.
  this->pcd_write_(REG_COMMAND, PCD_MF_AUTHENT);

  uint32_t start = millis();
  uint8_t n = 0;
  while ((uint32_t) (millis() - start) < 40) {
    n = this->pcd_read_(REG_COM_IRQ);
    if (n & 0x10) {  // IdleIRq: AUTH finished (success or ProtocolErr)
      uint8_t err = this->pcd_read_(REG_ERROR);
      this->pcd_write_(REG_COMMAND, PCD_IDLE);
      if (err & 0x13) {
        ESP_LOGD(TAG, "RFID classic AUTH cmd=0x%02X block=%u error err=0x%02X irq=0x%02X", auth_cmd,
                 (unsigned) block, err, n);
        return ST_ERROR;
      }
      if ((this->pcd_read_(REG_STATUS2) & 0x08) == 0) {
        ESP_LOGD(TAG, "RFID classic AUTH cmd=0x%02X block=%u crypto-off irq=0x%02X", auth_cmd, (unsigned) block, n);
        return ST_ERROR;
      }
      return ST_OK;
    }
    if (n & 0x01) {
      this->pcd_write_(REG_COMMAND, PCD_IDLE);
      ESP_LOGD(TAG, "RFID classic AUTH cmd=0x%02X block=%u timeout(timer) irq=0x%02X", auth_cmd, (unsigned) block, n);
      return ST_TIMEOUT;
    }
    delay(1);
  }
  this->pcd_write_(REG_COMMAND, PCD_IDLE);
  ESP_LOGD(TAG, "RFID classic AUTH cmd=0x%02X block=%u timeout(loop) irq=0x%02X", auth_cmd, (unsigned) block, n);
  return ST_TIMEOUT;
}

GuardianRfid::Status GuardianRfid::picc_request_a_() {
  this->pcd_clear_bit_(REG_COLL, 0x80);
  // WUPA, not REQA: update() always HLTA at the end of a poll. A PICC in HALT
  // must not answer REQA, so a held tag looked absent, have_current_ cleared,
  // and the next poll was a second rotate/enroll. WUPA wakes IDLE and HALT.
  uint8_t cmd = PICC_WUPA;
  uint8_t recv[2];
  uint8_t recv_len = 2;
  // WUPA is a 7-bit short frame. ATQA is 16 bits; a single noise byte is not a PICC.
  Status st = this->pcd_transceive_(&cmd, 1, recv, &recv_len, 7, SHORT_WAIT_MS);
  if (st != ST_OK)
    return st;
  if (recv_len != 2)
    return ST_TIMEOUT;
  // With the receiver opened up, two bytes of noise can turn up on their own.
  // ISO 14443-3 fixes the shape of a real ATQA: exactly one of bits 1-5 set in
  // the first byte, and nothing in the top half of the second.
  if (this->rf_sweep_) {
    uint8_t frame = (uint8_t) (recv[0] & 0x1F);
    if (frame == 0 || (frame & (frame - 1)) != 0 || (recv[1] & 0xF0) != 0)
      return ST_TIMEOUT;
  }
  return ST_OK;
}

GuardianRfid::Status GuardianRfid::picc_select_(uint8_t *sak) {
  this->uid_len_ = 0;
  uint8_t cascade_cmds[2] = {PICC_SEL_CL1, PICC_SEL_CL2};
  for (uint8_t level = 0; level < 2; level++) {
    // Per cascade level, not once per poll: ValuesAfterColl left set from the
    // previous level makes the next anticollision frame unreliable.
    this->pcd_clear_bit_(REG_COLL, 0x80);
    uint8_t ac[2] = {cascade_cmds[level], 0x20};
    uint8_t uid4[8];
    uint8_t uid4_len = 5;
    Status st = this->pcd_transceive_(ac, 2, uid4, &uid4_len);
    if (st != ST_OK)
      return st;
    if (uid4_len < 5)
      return ST_ERROR;
    // The anticollision response carries BCC instead of CRC_A, so this is the
    // whole integrity check available at this step.
    uint8_t bcc = uid4[0] ^ uid4[1] ^ uid4[2] ^ uid4[3];
    if (bcc != uid4[4])
      return ST_CRC;

    uint8_t sel[9];
    sel[0] = cascade_cmds[level];
    sel[1] = 0x70;
    memcpy(sel + 2, uid4, 4);
    sel[6] = bcc;
    if (!this->pcd_crc_(sel, 7, sel + 7))
      return ST_CRC;
    uint8_t resp[8];
    uint8_t resp_len = 3;
    st = this->pcd_transceive_(sel, 9, resp, &resp_len);
    if (st != ST_OK)
      return st;
    // SAK is one byte plus CRC_A, and it is the byte that decides Classic vs
    // NTAG. It used to be taken on resp_len >= 1 with the CRC never looked at,
    // which is the root of the "wrong card type" reports: RxCRCEn is off in
    // RxModeReg, so nothing else in this driver was checking it either. A SAK
    // we cannot verify is not a SAK - fail and let the next poll re-read.
    if (resp_len != 3 || !this->check_crc_a_(resp, 3)) {
      ESP_LOGD(TAG, "RFID SELECT level=%u bad SAK frame len=%u", (unsigned) level, (unsigned) resp_len);
      return ST_CRC;
    }
    *sak = resp[0];

    bool cascade = uid4[0] == 0x88;
    if (cascade) {
      if (this->uid_len_ + 3 > sizeof(this->uid_))
        return ST_ERROR;
      memcpy(this->uid_ + this->uid_len_, uid4 + 1, 3);
      this->uid_len_ += 3;
    } else {
      if (this->uid_len_ + 4 > sizeof(this->uid_))
        return ST_ERROR;
      memcpy(this->uid_ + this->uid_len_, uid4, 4);
      this->uid_len_ += 4;
    }
    if (!(*sak & 0x04))
      return ST_OK;
  }
  return ST_OK;
}

GuardianRfid::Status GuardianRfid::picc_hlta_() {
  uint8_t cmd[4] = {PICC_HLTA, 0x00, 0, 0};
  if (!this->pcd_crc_(cmd, 2, cmd + 2))
    return ST_CRC;
  uint8_t recv[1];
  uint8_t recv_len = 0;
  this->pcd_transceive_(cmd, 4, recv, &recv_len, 0, SHORT_WAIT_MS);
  return ST_OK;
}

bool GuardianRfid::reselect_() {
  // A failed MFAuthent drops the PICC out of the ACTIVE state. ISO 14443-3
  // wants a fresh WUPA + anticollision + SELECT before the next attempt, and
  // without one every "try the other key" path is talking to a card that is
  // no longer listening.
  this->pcd_stop_crypto1_();
  uint8_t saved[10];
  uint8_t saved_len = this->uid_len_;
  if (saved_len == 0 || saved_len > sizeof(saved))
    return false;
  memcpy(saved, this->uid_, saved_len);

  bool ok = this->picc_request_a_() == ST_OK;
  uint8_t sak = 0;
  if (ok)
    ok = this->picc_select_(&sak) == ST_OK && this->uid_len_ != 0;
  // Whatever we go on to authenticate and rotate must be the same card we
  // started with, not a second one that entered the field mid-sequence.
  if (ok && (this->uid_len_ != saved_len || memcmp(saved, this->uid_, saved_len) != 0)) {
    ESP_LOGD(TAG, "RFID reselect returned a different UID, abandoning");
    ok = false;
  }
  if (!ok) {
    // picc_select_ zeroes uid_len_ on entry and rebuilds as it goes, so a
    // failure part-way leaves a truncated UID behind. Put the caller's UID
    // back: everything downstream keys off it, including what update() latches.
    memcpy(this->uid_, saved, saved_len);
    this->uid_len_ = saved_len;
  }
  return ok;
}

GuardianRfid::Status GuardianRfid::ntag_read_(uint8_t page, uint8_t *out16) {
  uint8_t cmd[4] = {PICC_READ, page, 0, 0};
  if (!this->pcd_crc_(cmd, 2, cmd + 2))
    return ST_CRC;
  uint8_t recv[18];
  uint8_t recv_len = 18;
  Status st = this->pcd_transceive_(cmd, 4, recv, &recv_len);
  if (st != ST_OK)
    return st;
  if (recv_len == 1) {
    // Which 4-bit refusal a protected page gets is not something to depend on:
    // the NTAG21x datasheet lists 0h as "invalid argument" and 4h as the
    // password counter, and never says which of them AUTH0 produces. Only 4h and
    // 5h used to count, so a tag that says 0h was a bad frame for ever and was
    // never asked for its password. 0h is also what an empty byte looks like, so
    // it has to have arrived as four bits.
    if (recv[0] == 0x04 || (recv[0] == 0x05 && !this->picc_classic_))
      return ST_NAK;
    if (recv[0] == 0x00 && !this->picc_classic_ && (this->pcd_read_(REG_CONTROL) & 0x07) == 4)
      return ST_NAK;
    // 1h, and 5h from a MIFARE Classic, are the card reporting OUR frame as
    // garbled. That is the link talking, not a refusal.
    return ST_ERROR;
  }
  if (recv_len < 16)
    return ST_ERROR;
  // 16 data bytes + CRC_A. Without this check a garbled read reached
  // verify_mac_ and came back as bad_mac - a security verdict against the
  // card's owner for what was actually a bad frame on the coil.
  if (recv_len < 18 || !this->check_crc_a_(recv, 18)) {
    ESP_LOGD(TAG, "RFID READ page=%u bad frame len=%u", (unsigned) page, (unsigned) recv_len);
    return ST_CRC;
  }
  memcpy(out16, recv, 16);
  return ST_OK;
}

GuardianRfid::Status GuardianRfid::ntag_write_(uint8_t page, const uint8_t in4[4]) {
  uint8_t cmd[8];
  cmd[0] = PICC_UL_WRITE;
  cmd[1] = page;
  memcpy(cmd + 2, in4, 4);
  if (!this->pcd_crc_(cmd, 6, cmd + 6))
    return ST_CRC;
  uint8_t recv[4];
  uint8_t recv_len = 4;
  Status st = this->pcd_transceive_(cmd, 8, recv, &recv_len);
  if (st != ST_OK)
    return st;
  // 4-bit ACK 0xA can land in either nibble depending on RxLastBits.
  if (picc_ack_ok(recv, recv_len))
    return ST_OK;
  return ST_NAK;
}

GuardianRfid::Status GuardianRfid::ntag_pwd_auth_(const uint8_t pwd[4], uint8_t pack[2]) {
  uint8_t cmd[8];
  cmd[0] = PICC_PWD_AUTH;
  memcpy(cmd + 1, pwd, 4);
  if (!this->pcd_crc_(cmd, 5, cmd + 5))
    return ST_CRC;
  uint8_t recv[8];
  uint8_t recv_len = 4;
  Status st = this->pcd_transceive_(cmd, 7, recv, &recv_len);
  if (st != ST_OK)
    return st;
  // 1h is the card reporting a parity or CRC error in what we sent. Every other
  // single nibble is a wrong password.
  if (recv_len < 2)
    return recv[0] == 0x01 ? ST_CRC : ST_NAK;
  pack[0] = recv[0];
  pack[1] = recv[1];
  // PACK comes with a CRC and nothing looked at it, so one garbled answer was
  // "wrong password": a registered key reported as a foreign card.
  return recv_len >= 4 && this->check_crc_a_(recv, 4) ? ST_OK : ST_CRC;
}

GuardianRfid::Status GuardianRfid::ntag_get_version_(uint8_t *out8) {
  uint8_t cmd[3] = {PICC_GET_VERSION, 0, 0};
  if (!this->pcd_crc_(cmd, 1, cmd + 1))
    return ST_CRC;
  uint8_t recv[10];
  uint8_t recv_len = 10;
  Status st = this->pcd_transceive_(cmd, 3, recv, &recv_len);
  if (st != ST_OK || recv_len < 8)
    return ST_UNSUPPORTED;
  // out8[6] is the storage size that picks which CFG pages protect_ntag_
  // writes to, so a garbled version response would aim the PWD write at the
  // wrong page. 8 bytes + CRC_A; treat an unverifiable one as no version at
  // all, which falls back to the NTAG213 page addresses.
  if (recv_len < 10 || !this->check_crc_a_(recv, 10))
    return ST_UNSUPPORTED;
  memcpy(out8, recv, 8);
  return ST_OK;
}

GuardianRfid::Status GuardianRfid::mifare_write_block_(uint8_t block, const uint8_t in16[16]) {
  uint8_t cmd[4] = {PICC_MF_WRITE, block, 0, 0};
  if (!this->pcd_crc_(cmd, 2, cmd + 2))
    return ST_CRC;
  uint8_t recv[4];
  uint8_t recv_len = 4;
  Status st = this->pcd_transceive_(cmd, 4, recv, &recv_len);
  if (st != ST_OK)
    return st;
  if (!picc_ack_ok(recv, recv_len))
    return ST_NAK;

  uint8_t data[18];
  memcpy(data, in16, 16);
  if (!this->pcd_crc_(data, 16, data + 16))
    return ST_CRC;
  recv_len = 4;
  st = this->pcd_transceive_(data, 18, recv, &recv_len);
  if (st != ST_OK)
    return st;
  if (!picc_ack_ok(recv, recv_len))
    return ST_NAK;
  return ST_OK;
}

// ESPHome's own hmac_sha256 component is not used here: it discards every
// status code, and the callers below depend on a failure being reported.
bool GuardianRfid::hmac_sha256_(const uint8_t *data, size_t len, uint8_t out32[32]) {
  uint8_t mac[32];
#ifdef GUARDIAN_HMAC_PSA
  const psa_algorithm_t alg = PSA_ALG_HMAC(PSA_ALG_SHA_256);
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
  psa_set_key_algorithm(&attributes, alg);
  mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
  psa_status_t status = psa_import_key(&attributes, this->master_key_, sizeof(this->master_key_), &key);
  if (status != PSA_SUCCESS) {
    ESP_LOGE(TAG, "HMAC key import failed (%d)", (int) status);
    return false;
  }
  size_t mac_len = 0;
  status = psa_mac_compute(key, alg, data, len, mac, sizeof(mac), &mac_len);
  psa_destroy_key(key);
  if (status != PSA_SUCCESS || mac_len != sizeof(mac)) {
    ESP_LOGE(TAG, "HMAC failed (%d)", (int) status);
    return false;
  }
#else
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  const bool ok = info != nullptr && mbedtls_md_setup(&ctx, info, 1) == 0 &&
                  mbedtls_md_hmac_starts(&ctx, this->master_key_, sizeof(this->master_key_)) == 0 &&
                  mbedtls_md_hmac_update(&ctx, data, len) == 0 && mbedtls_md_hmac_finish(&ctx, mac) == 0;
  mbedtls_md_free(&ctx);
  if (!ok) {
    ESP_LOGE(TAG, "HMAC failed");
    return false;
  }
#endif
  memcpy(out32, mac, sizeof(mac));
  return true;
}

// Every derivation below is UID-bound, and every one of them can FAIL.
//
// hmac_sha256_ returns false when the crypto library reports any error, and its
// out32 is then never written. All five call sites used to discard that,
// memcpy'ing uninitialised stack into a password, a Crypto1 key or a MAC. For
// verification that is merely fail-closed - garbage never equals the card's MAC
// - but for the WRITE paths it is fail-corrupt: fill_payload_ would burn a
// garbage MAC onto a card, and write_payload_'s read-back verify would PASS,
// because it compares the card against what we intended to write rather than
// against what we should have written. The card is then reported "enrolled"
// while being permanently unusable, and the only way back is re-enrollment.
// So every derivation returns bool and every caller is required to check it.
//
// The three buffers below are sized to fit exactly, and that is a load-bearing
// invariant with no margin: label + uid_len_ must not exceed them. uid_len_ is
// bounded to 10 by picc_select_, but the bound lives 200 lines away from the
// memcpy that depends on it, so it is asserted here as well. A future change to
// uid_[], to the cascade depth, or to a label length would otherwise overflow
// silently.
// ISO/IEC 14443-3 defines exactly three UID sizes: 4 (single), 7 (double
// cascade) and 10 (triple cascade) bytes. Both bounds are relied on by
// compute_mac_'s domain-separation argument - see the long note there.
static const size_t MIN_UID_LEN = 4;
static const size_t MAX_UID_LEN = 10;

void GuardianRfid::derive_pwd_pack_(uint8_t pwd[4], uint8_t pack[2], bool *ok) {
  *ok = false;
  if (this->uid_len_ == 0 || this->uid_len_ > MAX_UID_LEN)
    return;
  uint8_t buf[4 + MAX_UID_LEN];
  uint8_t out[32];
  memcpy(buf, "pwd", 3);
  memcpy(buf + 3, this->uid_, this->uid_len_);
  if (!this->hmac_sha256_(buf, 3 + this->uid_len_, out))
    return;
  memcpy(pwd, out, 4);

  memcpy(buf, "pack", 4);
  memcpy(buf + 4, this->uid_, this->uid_len_);
  if (!this->hmac_sha256_(buf, 4 + this->uid_len_, out))
    return;
  memcpy(pack, out, 2);
  *ok = true;
}

void GuardianRfid::derive_classic_keys_(uint8_t key_a[6], uint8_t key_b[6], bool *ok) {
  // Same construction as derive_pwd_pack_, different labels: two independent
  // 6-byte Crypto1 keys bound to this card's UID. Both are secret, so the
  // sector stays unreadable whichever key an attacker's reader tries.
  *ok = false;
  if (this->uid_len_ == 0 || this->uid_len_ > MAX_UID_LEN)
    return;
  uint8_t buf[4 + MAX_UID_LEN];
  uint8_t out[32];
  memcpy(buf, "clsA", 4);
  memcpy(buf + 4, this->uid_, this->uid_len_);
  if (!this->hmac_sha256_(buf, 4 + this->uid_len_, out))
    return;
  memcpy(key_a, out, 6);

  memcpy(buf, "clsB", 4);
  memcpy(buf + 4, this->uid_, this->uid_len_);
  if (!this->hmac_sha256_(buf, 4 + this->uid_len_, out))
    return;
  memcpy(key_b, out, 6);
  *ok = true;
}

bool GuardianRfid::compute_mac_(const uint8_t card_id[8], uint32_t counter, uint8_t mac16[16]) {
  // uid_len_ == 0 would drop the UID binding entirely and make one MAC valid on
  // every card. update() already refuses to call handle_selected_ in that state,
  // but "the UID is in the MAC" is the whole security property and it is
  // asserted where it is relied on rather than only where it happens to hold.
  if (this->uid_len_ == 0 || this->uid_len_ > MAX_UID_LEN)
    return false;
  // NO domain-separation label here, deliberately, and this is the one place in
  // this pass where the safer-looking change is the wrong one.
  //
  // This construction is distinguished from the pwd/pack/clsA/clsB ones only by
  // an accident of LENGTH: their inputs are label + uid, at most 4 + 10 = 14
  // bytes, while this one is uid + card_id + counter, at least 1 + 8 + 4 = 13
  // and in practice 4 + 8 + 4 = 16 or more. Prefixing "mac1" would state that
  // separation explicitly instead of relying on it.
  //
  // It would also change the MAC of every card in existence. The MAC is what is
  // STORED ON THE CARD; changing its input makes every enrolled card fail
  // verify_mac_, which is not a lockout that degrades gracefully - it is every
  // key in the house becoming a bad_mac security alarm at the door, at once,
  // with re-enrollment as the only recovery. That is the same cost this pass
  // refuses to pay for key rotation, and it buys nothing: no collision is
  // reachable today, because no two labelled inputs can reach 16 bytes.
  //
  // So the invariant is ENFORCED rather than replaced, and enforcing it means
  // being precise about WHY it holds. The longest labelled input is
  // 4 + MAX_UID_LEN = 14 bytes. The shortest MAC input is
  // MIN_UID_LEN + 8 + 4 = 16 bytes. 16 > 14, so no labelled input can ever
  // equal a MAC input and the two derivations cannot collide.
  //
  // That argument depends entirely on MIN_UID_LEN. ISO/IEC 14443-3 defines
  // exactly three UID sizes - 4, 7 and 10 bytes - so 4 is the real floor, but
  // nothing upstream was asserting it: uid_len_ is accumulated in 3- and 4-byte
  // cascade steps and a truncated read could leave it smaller. At uid_len_ = 1
  // the MAC input is 13 bytes and "clsA" + a 9-byte UID is also 13, and the
  // separation silently stops being true. So the floor is checked here, where
  // the argument is made, and the static_assert is what a future change to any
  // of the three lengths trips at compile time.
  static_assert(MIN_UID_LEN + 8 + 4 > 4 + MAX_UID_LEN,
                "MAC input must stay longer than any labelled derivation input, or "
                "compute_mac_ needs its own domain-separation label - which changes "
                "every enrolled card's MAC and requires re-enrolling the house");
  if (this->uid_len_ < MIN_UID_LEN)
    return false;
  uint8_t buf[MAX_UID_LEN + 8 + 4];
  memcpy(buf, this->uid_, this->uid_len_);
  size_t n = this->uid_len_;
  memcpy(buf + n, card_id, 8);
  n += 8;
  put_be32(buf + n, counter);
  n += 4;
  uint8_t out[32];
  if (!this->hmac_sha256_(buf, n, out))
    return false;
  memcpy(mac16, out, 16);
  return true;
}

bool GuardianRfid::verify_mac_(const uint8_t card_id[8], uint32_t counter, const uint8_t mac16[16]) {
  uint8_t expect[16];
  if (!this->compute_mac_(card_id, counter, expect))
    return false;
  // Constant-time. memcmp is a byte-or-word loop with an early exit, so its
  // timing carries how many leading bytes of a forged MAC were correct. In THIS
  // system that leak is not exploitable - one measurement per 500 ms poll,
  // against RF and delay(10) jitter orders of magnitude larger than the
  // difference - but a MAC compared with memcmp is a defect whatever the
  // surrounding timings happen to be, and the fix costs nothing.
  uint8_t diff = 0;
  for (size_t i = 0; i < 16; i++)
    diff |= (uint8_t) (expect[i] ^ mac16[i]);
  return diff == 0;
}

bool GuardianRfid::fill_payload_(const uint8_t card_id[8], uint32_t counter, uint8_t pages[9][4]) {
  uint8_t mac[16];
  // Computed FIRST. Nothing is written into pages[] unless the MAC is real, so
  // a caller that ignores the return value still cannot ship a half-built
  // payload built around uninitialised stack.
  if (!this->compute_mac_(card_id, counter, mac))
    return false;
  memcpy(pages[0], MAGIC, 4);
  pages[1][0] = PAYLOAD_VERSION;
  pages[1][1] = 0;
  pages[1][2] = 0;
  pages[1][3] = 0;
  memcpy(pages[2], card_id, 4);
  memcpy(pages[3], card_id + 4, 4);
  put_be32(pages[4], counter);
  memcpy(pages[5], mac, 4);
  memcpy(pages[6], mac + 4, 4);
  memcpy(pages[7], mac + 8, 4);
  memcpy(pages[8], mac + 12, 4);
  return true;
}

const char *GuardianRfid::status_name_(Status st) const {
  switch (st) {
    case ST_OK:
      return "ok";
    case ST_TIMEOUT:
      return "timeout";
    case ST_ERROR:
      return "error";
    case ST_NAK:
      return "nak";
    case ST_CRC:
      return "crc";
    case ST_COLLISION:
      return "collision";
    case ST_UNSUPPORTED:
      return "unsupported";
  }
  return "?";
}

bool GuardianRfid::write_payload_(const uint8_t pages[9][4]) {
  if (this->picc_classic_)
    return this->classic_write_payload_(pages);
  // Counter page last. pages[4] is the on-card counter (NTAG page 8); pages[5-8]
  // are the MAC (pages 9-12). Writing the counter first, then lifting, left a
  // new counter with the old MAC: verify_mac_ failed forever and Home Assistant
  // saw bad_mac with an empty card_id — "card not recognised" until re-enroll.
  // MAC-first then counter means a torn write is either still the old consistent
  // payload or has the new MAC against the old counter, both healable. Identity
  // pages (magic / version / card_id) do not change on a rotate and go first.
  static const uint8_t kOrder[9] = {0, 1, 2, 3, 5, 6, 7, 8, 4};
  for (uint8_t n = 0; n < 9; n++) {
    uint8_t i = kOrder[n];
    uint8_t page = (uint8_t) (PAGE_MAGIC + i);
    bool ok = false;
    Status st = ST_ERROR;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
      st = this->ntag_write_(page, pages[i]);
      if (st == ST_OK)
        ok = true;
    }
    if (!ok) {
      ESP_LOGI(TAG, "RFID write fail page=%u status=%s source=%s", (unsigned) page, this->status_name_(st),
               this->source_.c_str());
      return false;
    }
  }
  // The pages went down one retry-loop at a time; the read-back gets the same
  // courtesy. Now that a garbled frame is reported as ST_CRC instead of being
  // copied out silently, a single bad read here would otherwise condemn a
  // write that actually succeeded.
  uint8_t check[9][4];
  Status rst = ST_ERROR;
  for (int attempt = 0; attempt < 3; attempt++) {
    rst = this->read_payload_(check);
    if (rst == ST_OK)
      break;
  }
  if (rst != ST_OK) {
    ESP_LOGI(TAG, "RFID write fail read-back status=%s source=%s", this->status_name_(rst), this->source_.c_str());
    return false;
  }
  if (memcmp(pages, check, sizeof(check)) != 0) {
    ESP_LOGI(TAG, "RFID write fail verify source=%s", this->source_.c_str());
    return false;
  }
  return true;
}

GuardianRfid::Status GuardianRfid::read_payload_(uint8_t pages[9][4]) {
  if (this->picc_classic_)
    return this->classic_read_payload_(pages);
  uint8_t block[16];
  // Three 16-byte reads cover pages 4-15.
  Status st = this->ntag_read_(4, block);
  if (st != ST_OK)
    return st;
  memcpy(pages[0], block, 16);
  st = this->ntag_read_(8, block);
  if (st != ST_OK)
    return st;
  memcpy(pages[4], block, 16);
  st = this->ntag_read_(12, block);
  if (st != ST_OK)
    return st;
  memcpy(pages[8], block, 4);
  return ST_OK;
}

GuardianRfid::Status GuardianRfid::classic_read_payload_(uint8_t pages[9][4]) {
  uint8_t blocks[3][16];
  for (uint8_t i = 0; i < 3; i++) {
    uint8_t block = (uint8_t) (CLASSIC_BLOCK0 + i);
    Status st = this->ntag_read_(block, blocks[i]);
    if (st != ST_OK) {
      ESP_LOGD(TAG, "RFID classic read block=%u status=%s", (unsigned) block, this->status_name_(st));
      return st;
    }
  }
  memcpy(pages[0], blocks[0], 16);
  memcpy(pages[4], blocks[1], 16);
  memcpy(pages[8], blocks[2], 4);
  return ST_OK;
}

bool GuardianRfid::classic_write_payload_(const uint8_t pages[9][4]) {
  uint8_t blocks[3][16];
  memcpy(blocks[0], pages[0], 16);
  memcpy(blocks[1], pages[4], 16);
  memcpy(blocks[2], pages[8], 4);
  memset(blocks[2] + 4, 0, 12);
  // Block 4 is identity (unchanged on rotate). Block 6 is the MAC tail. Block 5
  // holds the counter and the first 12 MAC bytes — that is the commit. Same
  // reason as NTAG: a lift after the counter block used to leave a new counter
  // with a mixed MAC that nothing could verify, which is a dead key.
  static const uint8_t kOrder[3] = {0, 2, 1};
  for (uint8_t n = 0; n < 3; n++) {
    uint8_t i = kOrder[n];
    uint8_t block = (uint8_t) (CLASSIC_BLOCK0 + i);
    bool ok = false;
    Status st = ST_ERROR;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
      st = this->mifare_write_block_(block, blocks[i]);
      if (st == ST_OK)
        ok = true;
    }
    if (!ok) {
      ESP_LOGI(TAG, "RFID classic write fail block=%u status=%s source=%s", (unsigned) block, this->status_name_(st),
               this->source_.c_str());
      return false;
    }
  }
  uint8_t check[9][4];
  Status rst = ST_ERROR;
  for (int attempt = 0; attempt < 3; attempt++) {
    rst = this->classic_read_payload_(check);
    if (rst == ST_OK)
      break;
  }
  if (rst != ST_OK) {
    ESP_LOGI(TAG, "RFID classic write fail read-back status=%s source=%s", this->status_name_(rst),
             this->source_.c_str());
    return false;
  }
  if (memcmp(pages, check, sizeof(check)) != 0) {
    ESP_LOGI(TAG, "RFID classic write fail verify source=%s", this->source_.c_str());
    return false;
  }
  return true;
}

GuardianRfid::Status GuardianRfid::classic_authenticate_() {
  // Sector 1 only, never sector 0. Diversified Key A first, so an upgraded
  // card authenticates on the first attempt and the public transport key is
  // never put on the air for it. Fall back to the transport key for cards
  // that have not been upgraded yet, and re-select between every attempt.
  uint8_t key_a[6], key_b[6];
  bool derived = false;
  this->derive_classic_keys_(key_a, key_b, &derived);
  // ST_ERROR, not a fall-through to the transport key. Without the diversified
  // key there is nothing to authenticate WITH, and continuing would try the
  // public key as if the card were legacy - turning a transient mbedtls failure
  // into an unnecessary trailer rewrite on a card that was already upgraded.
  if (!derived) {
    ESP_LOGW(TAG, "RFID classic AUTH skipped: key derivation failed source=%s", this->source_.c_str());
    return ST_ERROR;
  }

  Status st = this->pcd_mf_authent_(PICC_MF_AUTH_A, CLASSIC_BLOCK0, key_a);
  if (st == ST_OK) {
    this->classic_legacy_key_ = false;
    ESP_LOGD(TAG, "RFID classic AUTH key=diversified-A block=%u ok", (unsigned) CLASSIC_BLOCK0);
    return ST_OK;
  }
  // The diversified key was rejected, so this card has not been upgraded (or is
  // not ours). Falling back to the published transport key is what adopts an
  // existing card and what makes a factory-blank card enrollable - and it is
  // also the permanent downgrade path, so a household that has finished
  // upgrading can switch it off.
  //
  // Enrollment is exempt on purpose. A factory Classic card authenticates with
  // NOTHING ELSE, so refusing the transport key while enrolling would not
  // harden anything, it would just make Classic enrollment impossible and the
  // failure would read as "this card is broken".
  if (!this->allow_transport_key_ && !this->enrollment_on_()) {
    ESP_LOGI(TAG,
             "RFID classic AUTH refused: card is still on the transport key and "
             "allow_transport_key is off source=%s uid_bytes=%u",
             this->source_.c_str(), (unsigned) this->uid_len_);
    return ST_NAK;
  }
  ESP_LOGD(TAG, "RFID classic AUTH key=diversified-A block=%u status=%s, trying transport key",
           (unsigned) CLASSIC_BLOCK0, this->status_name_(st));

  if (!this->reselect_())
    return ST_TIMEOUT;
  st = this->pcd_mf_authent_(PICC_MF_AUTH_A, CLASSIC_BLOCK0, CLASSIC_TRANSPORT_KEY);
  if (st == ST_OK) {
    this->classic_legacy_key_ = true;
    ESP_LOGD(TAG, "RFID classic AUTH key=transport-A block=%u ok (upgrade pending)",
             (unsigned) CLASSIC_BLOCK0);
    return ST_OK;
  }

  if (!this->reselect_())
    return ST_TIMEOUT;
  st = this->pcd_mf_authent_(PICC_MF_AUTH_B, CLASSIC_BLOCK0, CLASSIC_TRANSPORT_KEY);
  if (st == ST_OK) {
    this->classic_legacy_key_ = true;
    ESP_LOGD(TAG, "RFID classic AUTH key=transport-B block=%u ok (upgrade pending)",
             (unsigned) CLASSIC_BLOCK0);
    return ST_OK;
  }
  ESP_LOGD(TAG, "RFID classic AUTH every key rejected block=%u status=%s", (unsigned) CLASSIC_BLOCK0,
           this->status_name_(st));
  return ST_NAK;
}

bool GuardianRfid::classic_upgrade_trailer_() {
  uint8_t key_a[6], key_b[6];
  bool derived = false;
  this->derive_classic_keys_(key_a, key_b, &derived);
  // A failed derivation here would write SIX UNINITIALISED STACK BYTES into the
  // sector trailer as Key A. The sector would then authenticate with neither
  // the transport key nor any key this reader can recompute, and the card is
  // bricked - permanently, with no un-protect path in this component. Refusing
  // to write is a deferred upgrade; writing is an unrecoverable card.
  if (!derived) {
    ESP_LOGW(TAG, "RFID classic trailer upgrade skipped: key derivation failed source=%s",
             this->source_.c_str());
    return false;
  }

  uint8_t trailer[16];
  memcpy(trailer, key_a, 6);
  memcpy(trailer + 6, CLASSIC_ACCESS_BYTES, 4);
  memcpy(trailer + 10, key_b, 6);

  Status st = this->mifare_write_block_(CLASSIC_TRAILER, trailer);
  if (st != ST_OK) {
    ESP_LOGI(TAG, "RFID classic trailer write status=%s source=%s", this->status_name_(st),
             this->source_.c_str());
    return false;
  }
  // Prove the new key actually works before claiming the card is upgraded.
  // The trailer is write-only, so a read-back verify is not available here.
  if (!this->reselect_())
    return false;
  if (this->pcd_mf_authent_(PICC_MF_AUTH_A, CLASSIC_BLOCK0, key_a) != ST_OK) {
    ESP_LOGI(TAG, "RFID classic trailer written but new key did not authenticate source=%s",
             this->source_.c_str());
    return false;
  }
  this->classic_legacy_key_ = false;
  return true;
}

void GuardianRfid::maybe_upgrade_classic_() {
  if (!this->picc_classic_ || !this->classic_legacy_key_)
    return;
  // Strictly best effort. A card that fails this is still a completely working
  // card on its old key and will be offered the upgrade again on the next tap;
  // a trailer failure must never turn a valid scan into a denial.
  //
  // This now runs BEFORE the payload write rather than after it, so that a
  // rotated counter, its fresh MAC, and a newly minted card_id are never put on
  // the air inside a Crypto1 session keyed with the published transport key.
  // That reordering moves the risk: the caller writes the payload immediately
  // after this returns, and a FAILED upgrade leaves the session in whatever
  // state the failure produced - classic_upgrade_trailer_ does a reselect_()
  // and re-authenticates on its success path, and does neither if it gave up
  // partway.
  //
  // Unrepaired, that turns "the upgrade was deferred" into "the payload write
  // also failed", which is a functional regression against the old ordering for
  // exactly the marginal-RF cards most likely to defer. So the session is put
  // back before returning. classic_authenticate_ tries the diversified key
  // first and falls back to the transport key, which is the right order either
  // way: if the trailer DID commit before the failure, the new key is now the
  // live one.
  if (this->classic_upgrade_trailer_()) {
    ESP_LOGI(TAG, "RFID classic sector key upgraded to per-card keys source=%s", this->source_.c_str());
    return;
  }
  ESP_LOGI(TAG, "RFID classic sector key upgrade deferred source=%s", this->source_.c_str());
  if (this->classic_authenticate_() != ST_OK) {
    ESP_LOGW(TAG, "RFID classic session lost after a deferred upgrade source=%s", this->source_.c_str());
  }
}

uint8_t GuardianRfid::cfg0_page_() const {
  switch (this->storage_size_) {
    case 0x11:
      return 0x83;  // NTAG215
    case 0x13:
      return 0xE3;  // NTAG216
    default:
      return 0x29;  // NTAG213
  }
}

bool GuardianRfid::protect_ntag_() {
  uint8_t pwd[4], pack[2];
  bool derived = false;
  this->derive_pwd_pack_(pwd, pack, &derived);
  // Writing an uninitialised-stack password would lock the card with a value
  // this reader can never recompute - unrecoverable, since a protected NTAG
  // refuses both the read and the rewrite and there is no un-protect path here.
  if (!derived) {
    ESP_LOGW(TAG, "RFID NTAG protect failed: password derivation failed source=%s",
             this->source_.c_str());
    return false;
  }
  uint8_t cfg0 = this->cfg0_page_();
  uint8_t pack_page[4] = {pack[0], pack[1], 0, 0};
  if (this->ntag_write_((uint8_t) (cfg0 + 2), pwd) != ST_OK)
    return false;
  if (this->ntag_write_((uint8_t) (cfg0 + 3), pack_page) != ST_OK)
    return false;
  uint8_t cfg1[4] = {0x80, 0x00, 0x00, 0x00};  // PROT=1, AUTHLIM=0
  if (this->ntag_write_((uint8_t) (cfg0 + 1), cfg1) != ST_OK)
    return false;
  uint8_t cfg0b[4] = {0x00, 0x00, 0x00, PAGE_MAGIC};  // AUTH0 = page 4
  return this->ntag_write_(cfg0, cfg0b) == ST_OK;
}

bool GuardianRfid::frame_error_(Status st) {
  return st == ST_TIMEOUT || st == ST_CRC || st == ST_COLLISION || st == ST_ERROR;
}

bool GuardianRfid::authenticate_ntag_(Status *st) {
  uint8_t pwd[4], pack[2], got[2];
  bool derived = false;
  // A failed derivation is not a link error and must not be retried as one.
  *st = ST_UNSUPPORTED;
  this->derive_pwd_pack_(pwd, pack, &derived);
  if (!derived) {
    ESP_LOGW(TAG, "RFID NTAG auth failed: password derivation failed source=%s",
             this->source_.c_str());
    return false;
  }
  got[0] = (uint8_t) ~pack[0];  // so that no answer can never be a match
  got[1] = (uint8_t) ~pack[1];
  *st = this->ntag_pwd_auth_(pwd, got);
  // The right PACK with a damaged checksum is still the right PACK; the payload
  // behind it is verified on its own. The wrong one with a damaged checksum
  // stays ST_CRC, which callers retry.
  if (*st != ST_OK && *st != ST_CRC)
    return false;
  // Constant-time, for the same reason as verify_mac_. PACK is only 16 bits and
  // a failure here yields no access, so the leak is worth little - but it costs
  // one line to not have it.
  return (uint8_t) ((got[0] ^ pack[0]) | (got[1] ^ pack[1])) == 0;
}

bool GuardianRfid::enrollment_on_() const {
  return this->enrollment_ != nullptr && this->enrollment_->has_state() && this->enrollment_->state;
}

bool GuardianRfid::transient_(const char *what, Status st) {
  if (st != ST_TIMEOUT && st != ST_CRC && st != ST_COLLISION && st != ST_ERROR)
    return false;
  if (this->transient_retries_ >= MAX_TRANSIENT_RETRIES &&
      (uint32_t) (millis() - this->first_transient_ms_) >= LINK_GIVE_UP_MS)
    return false;  // Budget spent: let the caller report a verdict rather than spin.
  this->link_error_ = true;
  ESP_LOGD(TAG, "RFID %s transient status=%s attempt=%u source=%s", what, this->status_name_(st),
           (unsigned) (this->transient_retries_ + 1), this->source_.c_str());
  return true;
}

bool GuardianRfid::same_uid_(const uint8_t *uid, uint8_t len) const {
  return this->have_current_ && this->current_uid_len_ == len && memcmp(this->current_uid_, uid, len) == 0;
}

void GuardianRfid::fire_scan_(const char *result, bool rotated) {
  this->result_ = result;
  this->rotated_ = rotated;
  this->latch_published_uid_();
  for (auto &cb : this->scan_callbacks_)
    cb();
}

void GuardianRfid::defer_write_fail_() {
  this->pending_retry_ = true;
  ESP_LOGI(TAG, "RFID write fail, retrying silently source=%s", this->source_.c_str());
}

void GuardianRfid::latch_published_uid_() {
  this->scan_published_ = true;
  if (this->uid_len_ > 0 && this->uid_len_ <= sizeof(this->published_uid_)) {
    memcpy(this->published_uid_, this->uid_, this->uid_len_);
    this->published_uid_len_ = this->uid_len_;
  } else if (this->current_uid_len_ > 0 && this->current_uid_len_ <= sizeof(this->published_uid_)) {
    memcpy(this->published_uid_, this->current_uid_, this->current_uid_len_);
    this->published_uid_len_ = this->current_uid_len_;
  }
}

void GuardianRfid::clear_published_uid_() {
  this->scan_published_ = false;
  this->published_uid_len_ = 0;
}

bool GuardianRfid::same_published_uid_(const uint8_t *uid, uint8_t len) const {
  return this->scan_published_ && this->published_uid_len_ == len && len > 0 &&
         memcmp(this->published_uid_, uid, len) == 0;
}

bool GuardianRfid::is_mifare_classic_sak_(uint8_t sak) const {
  return sak == 0x08 || sak == 0x18 || sak == 0x09 || sak == 0x19;
}

uint32_t GuardianRfid::next_counter_(uint32_t counter) {
  uint32_t next = counter + 1;
  if (next == 0)
    next = 1;
  return next;
}

void GuardianRfid::attempt_rotate_write_(const uint8_t card_id[8], uint32_t next, bool fire_ok_on_fill_fail) {
  uint8_t next_pages[9][4];
  if (!this->fill_payload_(card_id, next, next_pages)) {
    // The card is genuine if we just verified, so this is not a security
    // verdict and must not become one. Report the scan on the counter we
    // READ and rotate nothing: write_payload_'s read-back compares the card
    // against next_pages, so a garbage MAC here would VERIFY and the card
    // would be left permanently unreadable by its own reader.
    ESP_LOGW(TAG, "RFID rotate skipped: MAC derivation failed source=%s", this->source_.c_str());
    if (fire_ok_on_fill_fail) {
      this->fire_scan_("ok", false);
    } else {
      this->defer_write_fail_();
    }
    return;
  }
  memcpy(this->retry_card_id_, card_id, 8);
  this->retry_next_counter_ = next;
  this->have_retry_target_ = true;
  for (auto &cb : this->write_begin_callbacks_)
    cb();
  // Upgrade the Classic sector BEFORE writing the new payload, not after.
  //
  // Crypto1's keystream is fully determined by the key and the nonces, and
  // the transport key is published in this file. So every byte sent while
  // the session is open under FFFFFFFFFFFF is readable by a passive
  // eavesdropper. Writing the rotated counter and its fresh MAC first put
  // the new credential on the air in the clear, and then secured the sector
  // afterwards - protecting the card from that point on while handing away
  // the thing it was protecting.
  //
  // Upgrading first costs nothing: classic_upgrade_trailer_ re-authenticates
  // with the new Key A before returning true, so the session that follows is
  // already keyed with the diversified key and write_payload_ works
  // unchanged. It is still strictly best-effort - a failed upgrade logs
  // "deferred" and leaves the card usable - so this cannot turn a valid scan
  // into a denial.
  //
  // The trailer write itself remains the one exchange that is unavoidably
  // sent under the public key. That is inherent to adopting a factory card
  // and is why NTAG21x is the recommended medium.
  this->maybe_upgrade_classic_();
  // Session is already open: PWD_AUTH ran only if the read NAKed. Do not
  // PWD_AUTH factory blanks before a rotate — some clones drop SELECT.
  if (this->write_payload_(next_pages)) {
    this->card_id_hex_ = to_hex(card_id, 8);
    this->counter_ = next;
    this->pending_retry_ = false;
    this->have_retry_target_ = false;
    this->fire_scan_("ok", true);
  } else {
    this->defer_write_fail_();
  }
}

bool GuardianRfid::heal_torn_payload_(const uint8_t card_id[8], uint32_t counter, const uint8_t mac[16]) {
  // A dump clone is internally consistent (MAC matches its stored counter), so
  // matching counter-1 or counter+1 is a torn write, not a stale dump. Do not
  // rewrite a MAC for an arbitrary on-card counter — that would let a writer
  // who can already mutate bytes mint a valid credential at a chosen value.
  uint32_t recovered = 0;
  const char *how = nullptr;
  if (counter > 1 && this->verify_mac_(card_id, counter - 1, mac)) {
    // Counter page committed, MAC pages did not. Complete the payload for the
    // counter already on the card — that is the rotate we were in the middle of.
    recovered = counter;
    how = "counter-1";
  } else {
    uint32_t ahead = next_counter_(counter);
    if (this->verify_mac_(card_id, ahead, mac)) {
      // MAC pages committed, counter page did not (the new write order). Finish
      // by writing the matching counter.
      recovered = ahead;
      how = "counter+1";
    }
  }
  if (how != nullptr) {
    ESP_LOGI(TAG, "RFID torn-write recovery via %s source=%s counter=%u -> %u", how, this->source_.c_str(),
             (unsigned) counter, (unsigned) recovered);
    this->attempt_rotate_write_(card_id, recovered, false);
    return true;
  }
  if (this->have_retry_target_ && memcmp(card_id, this->retry_card_id_, 8) == 0) {
    ESP_LOGI(TAG, "RFID retrying stashed rotate source=%s counter=%u", this->source_.c_str(),
             (unsigned) this->retry_next_counter_);
    this->attempt_rotate_write_(card_id, this->retry_next_counter_, false);
    return true;
  }
  if (this->splice_recover_(card_id, counter, mac, &recovered)) {
    ESP_LOGI(TAG, "RFID torn-write recovery via splice source=%s counter=%u -> %u", this->source_.c_str(),
             (unsigned) counter, (unsigned) recovered);
    this->attempt_rotate_write_(card_id, recovered, false);
    return true;
  }
  return false;
}

// THE TEAR THE TWO CHECKS ABOVE CANNOT SEE, and the household's "my key stopped
// working after I tapped it at the door and went in".
//
// A rotate rewrites the MAC a page (NTAG, 4 bytes) or a block (Classic: bytes
// 12-15 in block 6, then the counter and bytes 0-11 in block 5) at a time. A
// lift between two of those writes leaves neither the old MAC nor the new one
// on the card but a SPLICE of the two, cut at a page boundary. counter-1 and
// counter+1 above only ever compared whole MACs, so a splice failed both, and
// the only thing that could heal it was the RAM stash on the reader that did
// the writing - which is gone after that reader rotates any other card, after a
// reboot, and was never there at all on the OTHER reader. A doorbell tap lifted
// mid-write and then a tap at the interior portal was therefore bad_mac on
// every later presentation: HOLD forever, until re-enrolled.
//
// Each half of a splice is a slice of an HMAC this card's key produced for this
// card's uid and card_id, at two adjacent counters. Nobody without the master
// key can produce the higher one, so a splice is evidence of a torn genuine
// write, exactly like the whole-MAC cases above. A dump of the card at the lower
// counter already verifies as-is and already rotates to the higher one, so this
// lets a copy do nothing it could not do before.
//
// Both write orders are covered (MAC first then counter, which leaves the old
// counter; and the pre-forty-sixth-pass counter first, which leaves the new
// one), as are both halves on either side of every boundary, because which
// half landed first depends on the medium. On a match the card is rewritten
// consistently at the higher counter through the normal rotate path, which
// verifies by read-back before it reports anything.
bool GuardianRfid::splice_recover_(const uint8_t card_id[8], uint32_t counter, const uint8_t mac[16],
                                   uint32_t *recovered) {
  struct Pair {
    uint32_t lo, hi;
    bool ok;
  };
  const Pair pairs[2] = {
      {counter, next_counter_(counter), true},
      {counter - 1, counter, counter > 1},
  };
  static const uint8_t kSplits[3] = {4, 8, 12};
  for (const Pair &pair : pairs) {
    if (!pair.ok)
      continue;
    uint8_t lo_mac[16], hi_mac[16];
    if (!this->compute_mac_(card_id, pair.lo, lo_mac) || !this->compute_mac_(card_id, pair.hi, hi_mac))
      return false;
    for (uint8_t split : kSplits) {
      // Constant-time per candidate, like verify_mac_.
      uint8_t diff_hi_first = 0, diff_lo_first = 0;
      for (uint8_t i = 0; i < 16; i++) {
        const uint8_t want_hi_first = i < split ? hi_mac[i] : lo_mac[i];
        const uint8_t want_lo_first = i < split ? lo_mac[i] : hi_mac[i];
        diff_hi_first |= (uint8_t) (want_hi_first ^ mac[i]);
        diff_lo_first |= (uint8_t) (want_lo_first ^ mac[i]);
      }
      if (diff_hi_first == 0 || diff_lo_first == 0) {
        *recovered = pair.hi;
        return true;
      }
    }
  }
  return false;
}

void GuardianRfid::consume_payload_(uint8_t pages[9][4], bool have, bool ntag_pwd_ok) {
  // ntag_pwd_ok used to be `(void)`-discarded on this line, which meant the
  // NTAG password was never an AUTHENTICATION factor - only a confidentiality
  // one. A tag whose payload read with no password at all was accepted exactly
  // like one behind PROT=1, so the attack was not "break the password", it was
  // "do not set one": copy the 36 bytes onto an unprotected UID-writable NTAG,
  // the plain read succeeds, no NAK, PWD_AUTH is never attempted, the MAC
  // verifies against the spoofed UID, and the reader reports ok.
  //
  // It is now recorded and published. This does not by itself make the password
  // a factor - refusing an unprotected tag outright would lock out every card
  // enrolled before this pass, including any card the have_version_ bug left
  // unprotected, which is the population that most needs to be let in and
  // re-enrolled rather than turned away at the door. So the reader reports what
  // it saw and Home Assistant decides. `unprotected` is surfaced on the scan
  // so a household can see which of their keys are readable, and the honest
  // statement in INSTALL.md is that an unprotected NTAG is clonable.
  this->ntag_protected_ = ntag_pwd_ok;
  bool gdn1 = have && memcmp(pages[0], MAGIC, 4) == 0 && pages[1][0] == PAYLOAD_VERSION;

  if (gdn1) {
    uint8_t card_id[8];
    memcpy(card_id, pages[2], 8);
    uint32_t counter = be32(pages[4]);
    uint8_t mac[16];
    memcpy(mac, pages[5], 16);
    // Always publish the on-card id, even when the MAC fails. Clearing it in
    // handle_selected_ and then firing bad_mac left Home Assistant with nothing
    // to match, so a registered key painted "Card not recognised" and the only
    // recovery anyone found was re-enroll — which mints a new card_id and
    // masks the desync.
    this->card_id_hex_ = to_hex(card_id, 8);
    this->counter_ = counter;
    if (this->verify_mac_(card_id, counter, mac)) {
      if (this->enrollment_on_()) {
        // Already a Guardian card. HA binds or reports ENROLL_DUP. Do not rotate
        // during enrollment: a rotate that then fails the HA bind would desync
        // a card that was never stored.
        this->fire_scan_("ok", false);
        return;
      }

      if (this->have_retry_target_ && memcmp(card_id, this->retry_card_id_, 8) == 0 &&
          counter == this->retry_next_counter_) {
        // Write succeeded on the card, read-back did not, so the last poll
        // deferred. The payload is already at `next`. Rotating again would
        // skip a counter Home Assistant never saw.
        ESP_LOGI(TAG, "RFID rotate already on card, not rotating again source=%s counter=%u",
                 this->source_.c_str(), (unsigned) counter);
        this->pending_retry_ = false;
        this->have_retry_target_ = false;
        this->fire_scan_("ok", true);
        return;
      }

      this->attempt_rotate_write_(card_id, next_counter_(counter), true);
      return;
    }

    if (!this->enrollment_on_()) {
      if (this->heal_torn_payload_(card_id, counter, mac))
        return;
      this->fire_scan_("bad_mac");
      return;
    }
    // Partial enroll left GDN1 magic without a valid HMAC. Rewrite as a blank
    // rather than HOLDing forever on a tag that still accepts writes.
    ESP_LOGI(TAG, "RFID enroll overwriting GDN1 with bad MAC source=%s", this->source_.c_str());
  }

  if (!this->enrollment_on_()) {
    this->fire_scan_(have ? "bad_mac" : "unsupported_tag");
    return;
  }

  // Enrollment: blank, foreign, or corrupt GDN1. Same write on both media.
  uint8_t card_id[8];
  esp_fill_random(card_id, 8);
  uint8_t new_pages[9][4];
  if (!this->fill_payload_(card_id, 1, new_pages)) {
    ESP_LOGW(TAG, "RFID enroll aborted: MAC derivation failed source=%s", this->source_.c_str());
    this->defer_write_fail_();
    return;
  }
  for (auto &cb : this->write_begin_callbacks_)
    cb();
  // Upgrade first here too, for the same reason as the rotate path above: a
  // brand-new card_id and its MAC are exactly what must not be broadcast under
  // the published transport key. This is the first and only time this card_id
  // ever crosses the air.
  this->maybe_upgrade_classic_();
  if (!this->write_payload_(new_pages)) {
    this->defer_write_fail_();
    return;
  }
  // An NTAG is enrolled ONLY behind a confirmed password. There is no third
  // outcome here: either protect_ntag_() succeeded, or this is not an
  // enrollment.
  //
  // The previous shape of this line was
  //
  //     if (!picc_classic_ && have_version_ && !protect_ntag_()) { abort }
  //
  // with the comment below it explaining that the return value is now checked,
  // "so a card whose PWD/AUTH0 writes failed was still reported enrolled ...
  // with its payload left world-readable" could not happen any more. It could.
  // `have_version_` sits in the middle of the conjunction, so when GET_VERSION
  // had failed the whole condition was false, protect_ntag_() was NEVER CALLED,
  // and control fell straight through to fire_scan_("enrolled", true). The card
  // was bound to a slot with its payload readable by any phone, "enrolled" was
  // indistinguishable from a protected enrollment, and nothing was logged.
  //
  // That is the forty-second pass's failure a third time - a comment asserting
  // a guard holds, written above code where it does not - and it is why the
  // condition is now split into separate statements. A guard that can be
  // skipped by an unrelated clause in the same expression is not a guard, and
  // three of these have now shipped.
  //
  // have_version_ is not incidental either. cfg0_page_() needs it to know where
  // the config pages live, and it is false after ONE bad CRC on GET_VERSION
  // (ntag_get_version_ returns ST_UNSUPPORTED for a short frame or a failed
  // CRC), with no retry - while the write paths either side of it retry three
  // times. So the common case for reaching here unprotected was a single
  // garbled frame, not an exotic card.
  //
  // Failing is safe: the card holds a valid but unbound GDN1, and re-running
  // enrollment re-binds the same card_id.
  if (!this->picc_classic_) {
    if (!this->have_version_) {
      ESP_LOGW(TAG,
               "RFID enroll aborted: GET_VERSION failed, cannot locate the config pages to "
               "password-protect this tag. Re-present it. source=%s",
               this->source_.c_str());
      this->defer_write_fail_();
      return;
    }
    if (!this->protect_ntag_()) {
      ESP_LOGW(TAG, "RFID enroll aborted: NTAG password protection failed source=%s",
               this->source_.c_str());
      this->defer_write_fail_();
      return;
    }
    this->ntag_protected_ = true;
  }
  // The Classic upgrade already ran, before write_payload_ above, so that the
  // new card_id never crossed the air under the public transport key. It is
  // idempotent (it returns immediately unless classic_legacy_key_ is still
  // set), but calling it a second time here would only ever re-run on a card
  // whose upgrade had just failed - which is the "deferred" case that is meant
  // to be left alone until the next scan.
  this->ntag_protected_ = this->ntag_protected_ || !this->classic_legacy_key_;
  this->card_id_hex_ = to_hex(card_id, 8);
  this->counter_ = 1;
  this->pending_retry_ = false;
  this->have_retry_target_ = false;
  this->fire_scan_("enrolled", true);
}

void GuardianRfid::handle_selected_(uint8_t sak) {
  this->card_id_hex_.clear();
  this->counter_ = 0;
  this->rotated_ = false;
  this->picc_classic_ = false;
  this->have_version_ = false;
  this->classic_legacy_key_ = false;
  this->link_error_ = false;
  // Cleared per scan. A stale `true` from the previous card would report an
  // unprotected tag as protected, which is the one direction that matters.
  this->ntag_protected_ = false;

  if (!this->have_key_) {
    this->fire_scan_("unsupported_tag");
    return;
  }

  this->picc_classic_ = this->is_mifare_classic_sak_(sak);
  ESP_LOGD(TAG, "RFID SELECT sak=0x%02X branch=%s uid_bytes=%u", sak, this->picc_classic_ ? "classic" : "ntag",
           (unsigned) this->uid_len_);

  if (this->picc_classic_) {
    // Same HMAC+counter credential as NTAG; the sector is keyed with per-card
    // diversified keys (see classic_authenticate_ / classic_upgrade_trailer_).
    Status ast = this->classic_authenticate_();
    if (ast != ST_OK) {
      // ST_TIMEOUT here is "could not re-select between key attempts", i.e. a
      // link problem, not a verdict about the card. Retry it silently.
      if (ast != ST_NAK && this->transient_("classic auth", ast))
        return;
      // A Classic card does not say no. It goes quiet, and so does one whose
      // answer was lost, so on a weak link "every key rejected" is also what a
      // registered key looks like. A reader set up for a weak link makes the
      // card fail for the whole retry budget before calling it foreign.
      if (ast == ST_NAK && this->attempts_ > 1 && this->transient_("classic auth unconfirmed", ST_TIMEOUT))
        return;
      // Still a link problem once the budget is spent - not "this card is not
      // ours". It used to fall through to unsupported_tag.
      if (ast != ST_NAK) {
        this->give_up_link_("classic auth", ast);
        return;
      }
      ESP_LOGI(TAG, "RFID classic AUTH fail source=%s uid_bytes=%u", this->source_.c_str(),
               (unsigned) this->uid_len_);
      if (this->enrollment_on_()) {
        this->defer_write_fail_();
      } else {
        this->fire_scan_("unsupported_tag");
      }
      return;
    }
    uint8_t pages[9][4] = {};
    Status rst = this->read_payload_(pages);
    if (rst != ST_OK && rst != ST_NAK) {
      if (this->transient_("classic read", rst))
        return;
      this->give_up_link_("classic read", rst);
      return;
    }
    // Not a hardcoded `true`, which is what this used to pass. For a Classic
    // card "protected" means the sector opened with the DIVERSIFIED key, not
    // with the published transport key - a card still on FFFFFFFFFFFF is
    // readable by any reader on earth, which is the opposite of protected.
    this->consume_payload_(pages, rst == ST_OK, !this->classic_legacy_key_);
    return;
  }

  // GET_VERSION, retried. This one answer decides where the config pages live,
  // and therefore whether the tag can be password-protected at all - so a
  // single garbled frame used to be the difference between an enrollment and a
  // silently unprotected card. Every other write path here already retries
  // three times; this read, which gates all of them, retried zero times.
  uint8_t ver[8] = {0};
  this->have_version_ = false;
  for (uint8_t attempt = 0; attempt < 3; attempt++) {
    if (attempt > 0 && !this->reselect_())
      break;
    if (this->ntag_get_version_(ver) == ST_OK) {
      this->have_version_ = true;
      break;
    }
  }
  if (this->have_version_) {
    this->storage_size_ = ver[6];
  } else {
    this->storage_size_ = 0x0F;
    ESP_LOGD(TAG, "RFID GET_VERSION failed after 3 attempts source=%s", this->source_.c_str());
  }

  uint8_t pages[9][4] = {};
  Status rst = this->read_payload_(pages);
  bool authed = false;
  // Factory blanks read without PWD. PWD_AUTH first poisons some clones so the
  // following write never succeeds. Only AUTH after a NAK (AUTH0 already set).
  if (rst == ST_NAK) {
    Status ast = ST_UNSUPPORTED;
    authed = this->authenticate_ntag_(&ast);
    // A tag that refuses a command leaves ACTIVE as it does so (ISO 14443-3), and
    // one that has cannot hear PWD_AUTH. Select it again and ask once more. Twice,
    // because the first WUPA only knocks a still-ACTIVE tag back to IDLE.
    if (!authed && frame_error_(ast) && (this->reselect_() || this->reselect_()))
      authed = this->authenticate_ntag_(&ast);
    if (authed) {
      rst = this->read_payload_(pages);
    } else if (frame_error_(ast)) {
      // A GARBLED PWD_AUTH FRAME IS NOT A WRONG PASSWORD. Every key enrolled
      // since the forty-third pass is password-protected, so every scan goes
      // through this exchange - and one bad frame here left rst at NAK, no
      // transient retry (NAK is excluded below), consume_payload_ with no
      // payload, and "unsupported_tag": a registered key shown UNSUPPORTED and
      // latched until it was lifted. Random, and indistinguishable from a
      // foreign card. Retry it like any other link error.
      if (this->transient_("ntag pwd_auth", ast))
        return;
      this->give_up_link_("ntag pwd_auth", ast);
      return;
    } else {
      ESP_LOGI(TAG, "RFID PWD_AUTH fail source=%s uid_bytes=%u", this->source_.c_str(),
               (unsigned) this->uid_len_);
    }
  }
  // A garbled read must not be scored as bad_mac or blanked over during
  // enrollment. Re-read it while the tag is still on the coil - and once the
  // retry budget is spent, report a read failure rather than a verdict about
  // the card (it used to become bad_mac or unsupported_tag, and during
  // enrollment a blank-and-rewrite of a card it had not managed to read).
  if (rst != ST_OK && rst != ST_NAK) {
    if (this->transient_("ntag read", rst))
      return;
    this->give_up_link_("ntag read", rst);
    return;
  }
  this->consume_payload_(pages, rst == ST_OK, authed);
}

// The link failed repeatedly on a card that is still being presented. That is
// a statement about the radio (a wet or cold antenna, a card held at the edge of
// the field, a hurried tap), not about the card, so it must not be reported as
// bad_mac or unsupported_tag - Home Assistant renders those as HOLD-with-
// re-enroll advice and UNSUPPORTED respectively, and both stuck until the card
// was lifted. "read_fail" carries no card_id and Home Assistant answers it with
// a plain HOLD: lift it, tap again. During enrollment the existing silent
// retry is kept instead, so a card that could not be read is never blanked.
void GuardianRfid::give_up_link_(const char *what, Status st) {
  ESP_LOGW(TAG, "RFID %s gave up after %u link errors status=%s source=%s", what,
           (unsigned) (this->transient_retries_ + 1), this->status_name_(st), this->source_.c_str());
  if (this->enrollment_on_()) {
    this->defer_write_fail_();
  } else {
    this->fire_scan_("read_fail");
  }
}

void GuardianRfid::update() {
  if (this->is_failed())
    return;

  // miguelbalboa PICC_IsNewCardPresent: a previous higher baud would persist.
  this->pcd_write_(REG_TX_MODE, 0x00);
  this->pcd_write_(REG_RX_MODE, 0x08);  // keep RxNoErr; 0x00 would undo pcd_init_()
  this->pcd_write_(REG_MOD_WIDTH, 0x26);
  // Nothing else in this driver writes these registers, so a value that has
  // gone back is the PCD resetting under us (a sag on its supply). That reset
  // also took RxSelReg, TxASKReg and the timer, so re-run all of pcd_init_
  // rather than putting back the RF settings alone.
  if (this->rf_check_ && !this->rf_config_ok_()) {
    ESP_LOGW(TAG, "RFID PCD lost its RF configuration source=%s, re-initialising", this->source_.c_str());
    this->note_pcd_reset_();
    this->pcd_init_();
  }

  this->pcd_antenna_on_();
  // ISO 14443: unmodulated field after PICC power-up before WUPA. Asking 1 ms
  // after field-on is why NTAG213 once never answered at all.
  this->set_timeout(POLL_TIMER, FIELD_SETTLE_MS, [this]() {
    if (this->range_active_) {
      this->range_poll_();
    } else {
      this->poll_();
    }
  });
}

GuardianRfid::Status GuardianRfid::find_card_(uint8_t *sak, bool *answered) {
  *answered = false;
  Status last = ST_TIMEOUT;
  uint8_t failed_here = 0;
  bool was_ready = false;
  for (uint8_t attempt = 0; attempt < this->attempts_; attempt++) {
    // What worked last time first, then one of the others per try.
    this->use_profile_(attempt == 0 ? this->best_profile_ : this->next_profile_());
    Status st = this->picc_request_a_();
    // A card abandoned part-way through SELECT is in READY, where WUPA is an
    // error: it drops back to IDLE without a word and answers the NEXT one.
    if (st != ST_OK && was_ready)
      st = this->picc_request_a_();
    was_ready = false;
    ESP_LOGD(TAG, "RFID WUPA source=%s status=%d", this->source_.c_str(), (int) st);
    if (st != ST_OK)
      continue;
    *answered = true;
    this->wupa_answers_++;
    last = this->picc_select_(sak);
    if (last == ST_OK && this->uid_len_ != 0) {
      this->best_profile_ = this->profile_;
      return ST_OK;
    }
    if (last == ST_OK)
      last = ST_ERROR;
    was_ready = true;
    failed_here++;
    if (this->select_fails_ == 0)
      this->first_select_fail_ms_ = millis();
    if (this->select_fails_ < 0xFF)
      this->select_fails_++;
    this->select_fails_since_boot_++;
  }
  // The first poll of a streak, then once every two seconds: this log goes out
  // over the same Wi-Fi link as the scan it is about.
  if (failed_here > 0 && (this->select_fails_ == failed_here ||
                          (uint32_t) (millis() - this->select_fail_log_ms_) >= 2000)) {
    this->select_fail_log_ms_ = millis();
    // A card that answers WUPA and then cannot be selected is the signature of
    // a weak link: enough field to power it, not enough signal back. The
    // since-boot total makes a range problem visible without DEBUG.
    ESP_LOGW(TAG,
             "RFID PICC present but select failed source=%s status=%s uid_bytes=%u fails=%u total=%u of %u WUPA "
             "answers since boot",
             this->source_.c_str(), this->status_name_(last), (unsigned) this->uid_len_,
             (unsigned) this->select_fails_, (unsigned) this->select_fails_since_boot_,
             (unsigned) this->wupa_answers_);
  }
  return *answered ? last : ST_TIMEOUT;
}

void GuardianRfid::poll_() {
  uint8_t sak = 0;
  bool answered = false;
  Status st = this->find_card_(&sak, &answered);
  if (!answered) {
    this->pcd_stop_crypto1_();
    this->pcd_antenna_off_();
    this->select_fails_ = 0;
    this->select_fail_reported_ = false;
    this->transient_retries_ = 0;
    if (this->have_current_ || this->scan_published_ || this->pending_retry_) {
      if (this->presence_misses_ < 0xFF)
        this->presence_misses_++;
      // Half a poll of slack: the poll that falls due exactly at the timeout
      // must count, whichever side of it the scheduler landed on.
      const uint32_t gone = (uint32_t) (millis() - this->last_seen_ms_) + this->get_update_interval() / 2;
      const bool enough = this->presence_misses_ >= MIN_DROP_MISSES;
      const bool dropping_current = this->have_current_ && enough && gone >= this->presence_timeout_ms_;
      const bool dropping_published = enough && gone >= 2 * this->presence_timeout_ms_;
      // First miss and the drop only. At eight polls a second the ones between
      // are noise on a link that also carries the door events.
      if (this->presence_misses_ == 1 || dropping_current) {
        ESP_LOGI(TAG, "RFID presence miss source=%s streak=%u uid_bytes=%u %s", this->source_.c_str(),
                 (unsigned) this->presence_misses_, (unsigned) this->current_uid_len_,
                 dropping_current ? "(removed)" : "(not removed)");
      }
      if (dropping_current) {
        // Terminal write_fail only when this presentation never published a
        // scan. Silent in-coil retries must not spam HA, but lifting the tag
        // while the write is still failing is a real outcome.
        if (this->pending_retry_ && !this->scan_published_)
          this->fire_scan_("write_fail", false);
        this->have_current_ = false;
        this->pending_retry_ = false;
        this->current_uid_len_ = 0;
        this->skip_logged_ = false;
        for (auto &cb : this->removed_callbacks_)
          cb();
      }
      if (dropping_published) {
        this->clear_published_uid_();
        this->presence_misses_ = 0;
        this->skip_logged_ = false;
      }
    }
    return;
  }

  this->presence_misses_ = 0;
  this->last_seen_ms_ = millis();

  if (st != ST_OK) {
    // A tag that answers WUPA but never yields a CRC-clean SELECT is one this
    // driver cannot identify. Say so once, then stay quiet until it leaves the
    // field, rather than retrying forever with nothing on the display.
    // read_fail, not unsupported_tag: the tag never identified itself, so this
    // says nothing about whether it is ours. A registered key held at the edge
    // of the field was reported as a foreign card here.
    if (this->select_fails_ >= SELECT_FAIL_REPORT_AT && !this->select_fail_reported_ && !this->have_current_ &&
        (uint32_t) (millis() - this->first_select_fail_ms_) >= SELECT_FAIL_REPORT_MS) {
      this->select_fail_reported_ = true;
      this->fire_scan_("read_fail");
    }
    this->pcd_stop_crypto1_();
    this->pcd_antenna_off_();
    return;
  }
  // A read that only worked after retries is a card at the edge of the field.
  if (this->select_fails_ > 0) {
    ESP_LOGI(TAG, "RFID select succeeded after %u failed attempt(s) source=%s gain=%u dB threshold=0x%02X",
             (unsigned) this->select_fails_, this->source_.c_str(),
             (unsigned) RX_GAIN_DB[this->profiles_[this->profile_].gain], this->profiles_[this->profile_].threshold);
  }
  this->select_fails_ = 0;
  this->select_fail_reported_ = false;

  bool skip = (this->same_uid_(this->uid_, this->uid_len_) || this->same_published_uid_(this->uid_, this->uid_len_)) &&
              !this->pending_retry_;
  if (skip) {
    if (!this->skip_logged_) {
      this->skip_logged_ = true;
      ESP_LOGI(TAG, "RFID skip same UID source=%s uid_bytes=%u counter=%u skipped=true published=%s",
               this->source_.c_str(), (unsigned) this->uid_len_, (unsigned) this->counter_,
               this->scan_published_ ? "true" : "false");
    }
  } else {
    // A garbled frame part-way is retried here, on the same powered card with
    // the setting that just selected it, before the field is dropped. Bounded,
    // and only on a reader that was given more than one try per poll.
    const uint8_t retries_here = this->attempts_ > 1 ? 2 : 0;
    for (uint8_t tries = 0;; tries++) {
      this->handle_selected_(sak);
      if (!this->link_error_)
        break;
      // A garbled frame, not a verdict: handle_selected_ reported nothing.
      // Deliberately do NOT latch this UID, so the next poll re-reads the same
      // tag while it is still on the coil.
      //
      // This is the other half of the "scanning it one way says wrong card,
      // flipping it works" report. A single bad frame used to fire
      // unsupported_tag AND latch the UID, and because pending_retry_ is only
      // set on write failures the skip test then suppressed every retry. The
      // verdict stuck until the tag was physically lifted off the antenna -
      // which is exactly what flipping it does.
      // No HLTA: the card's state is already uncertain and the next poll opens
      // with WUPA, which wakes it from IDLE or HALT either way.
      if (this->transient_retries_ == 0)
        this->first_transient_ms_ = millis();
      if (this->transient_retries_ < 0xFF)
        this->transient_retries_++;
      // Twice: the first WUPA only knocks an ACTIVE card back to IDLE.
      if (tries < retries_here && (this->reselect_() || this->reselect_()))
        continue;
      // This setting selects the card but does not carry a whole exchange.
      this->best_profile_ = this->next_profile_();
      this->last_seen_ms_ = millis();
      this->pcd_stop_crypto1_();
      this->pcd_antenna_off_();
      return;
    }
    this->transient_retries_ = 0;
    memcpy(this->current_uid_, this->uid_, this->uid_len_);
    this->current_uid_len_ = this->uid_len_;
    this->have_current_ = true;
    this->last_seen_ms_ = millis();
  }

  this->picc_hlta_();
  this->pcd_stop_crypto1_();
  this->pcd_antenna_off_();
}

void GuardianRfid::start_range_test(uint32_t duration_ms) {
  if (this->is_failed())
    return;
  memset(this->range_tries_, 0, sizeof(this->range_tries_));
  memset(this->range_hits_, 0, sizeof(this->range_hits_));
  this->range_recent_ = 0;
  this->range_recent_len_ = 0;
  this->range_next_ = 0;
  this->range_uid_len_ = 0;
  this->range_end_ms_ = millis() + duration_ms;
  this->range_stop_ = false;
  this->range_active_ = true;
  this->range_status_ = "Hold a key against the cover";
  this->range_status_ms_ = millis();
  ESP_LOGI(TAG, "RFID range test started source=%s, scans are ignored for %u s", this->source_.c_str(),
           (unsigned) (duration_ms / 1000));
}

// Finished by the next poll rather than here, so it never runs in the middle of
// an exchange with the card.
void GuardianRfid::stop_range_test() {
  if (this->range_active_)
    this->range_stop_ = true;
}

uint8_t GuardianRfid::range_percent() const {
  if (this->range_recent_len_ == 0)
    return 0;
  uint8_t hits = 0;
  for (uint8_t i = 0; i < this->range_recent_len_; i++)
    hits = (uint8_t) (hits + (uint8_t) ((this->range_recent_ >> i) & 1));
  return (uint8_t) ((100u * hits) / this->range_recent_len_);
}

void GuardianRfid::range_poll_() {
  static const uint8_t kWindow = 48;
  bool was_ready = false;
  for (uint8_t n = 0; n < this->attempts_; n++) {
    // Every setting gets the same number of tries, interleaved, so moving the
    // key about favours none of them.
    this->range_next_ = (uint8_t) ((this->range_next_ + 1) % this->profile_count_);
    this->use_profile_(this->range_next_);
    Status st = this->picc_request_a_();
    if (st != ST_OK && was_ready)
      st = this->picc_request_a_();
    was_ready = false;
    bool hit = false;
    if (st == ST_OK) {
      uint8_t sak = 0;
      hit = this->picc_select_(&sak) == ST_OK && this->uid_len_ != 0;
      was_ready = !hit;
    }
    if (hit) {
      memcpy(this->range_uid_, this->uid_, this->uid_len_);
      this->range_uid_len_ = this->uid_len_;
      this->last_seen_ms_ = millis();
      this->picc_hlta_();
    }
    this->range_tries_[this->profile_]++;
    if (hit)
      this->range_hits_[this->profile_]++;
    this->range_recent_ = (this->range_recent_ << 1) | (hit ? 1 : 0);
    if (this->range_recent_len_ < kWindow)
      this->range_recent_len_++;
  }
  this->pcd_antenna_off_();

  const uint32_t now = millis();
  if (this->range_stop_ || (int32_t) (now - this->range_end_ms_) >= 0) {
    this->finish_range_test_();
    return;
  }
  if ((uint32_t) (now - this->range_status_ms_) < 1000)
    return;
  this->range_status_ms_ = now;
  const uint8_t pct = this->range_percent();
  const char *word = pct >= 70 ? "Strong" : pct >= 35 ? "Good" : pct > 0 ? "Weak" : "No key here";
  char line[48];
  if (pct > 0) {
    snprintf(line, sizeof(line), "%s (%u%%)", word, (unsigned) pct);
  } else {
    snprintf(line, sizeof(line), "%s", word);
  }
  this->range_status_ = line;
}

void GuardianRfid::finish_range_test_() {
  this->range_active_ = false;
  this->range_stop_ = false;
  uint32_t hits = 0;
  uint8_t best = 0;
  for (uint8_t i = 0; i < this->profile_count_; i++) {
    hits += this->range_hits_[i];
    if (this->range_hits_[i] > this->range_hits_[best])
      best = i;
    ESP_LOGI(TAG, "RFID range test gain=%u dB threshold=0x%02X read %u of %u", (unsigned) RX_GAIN_DB[this->profiles_[i].gain],
             this->profiles_[i].threshold, (unsigned) this->range_hits_[i], (unsigned) this->range_tries_[i]);
  }
  char line[64];
  if (hits < 10) {
    // Too little to choose on. Keep whatever was in use.
    snprintf(line, sizeof(line), hits == 0 ? "Finished: no key was seen" : "Finished: too few reads to tune");
  } else {
    this->best_profile_ = best;
    if (this->rf_sweep_) {
      RfProfile chosen = this->profiles_[best];
      this->profile_pref_.save(&chosen);
    }
    snprintf(line, sizeof(line), "Saved %u dB, read %u%% of tries", (unsigned) RX_GAIN_DB[this->profiles_[best].gain],
             (unsigned) ((100u * this->range_hits_[best]) / this->range_tries_[best]));
  }
  this->range_status_ = line;
  ESP_LOGI(TAG, "RFID range test ended source=%s: %s", this->source_.c_str(), line);
  // The key is probably still against the cover. It has not been scanned, and
  // the end of a test must not scan it: treat it as already read until lifted.
  if (this->range_uid_len_ > 0) {
    memcpy(this->uid_, this->range_uid_, this->range_uid_len_);
    this->uid_len_ = this->range_uid_len_;
    this->latch_published_uid_();
    this->presence_misses_ = 0;
  }
}

}  // namespace guardian_rfid
}  // namespace esphome
