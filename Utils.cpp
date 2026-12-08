#include <Arduino.h>
#include <time.h>
#include "Log.h"
#include "Utils.h"


/*********************************************************************
 * Timestamp class members
 ********************************************************************/
unsigned long Timestamp::epoch() {
  struct tm tmNow;
  time_t now;
  if(!getLocalTime(&tmNow,50)) return 0;
  time(&now);
  return now;
}
time_t Timestamp::now() {
  struct tm tmNow;
  getLocalTime(&tmNow,50);
  return mktime(&tmNow);
}
time_t Timestamp::getUTC() { 
  time_t t;
  time(&t);
  return t; 
}
time_t Timestamp::mkUTCTime(struct tm *dt) {
  time_t tsBadLocal = mktime(dt);

  struct tm tmUTC;
  struct tm tmLocal;
  gmtime_r(&tsBadLocal, &tmUTC);
  localtime_r(&tsBadLocal, &tmLocal);
  time_t tsBadUTC = mktime(&tmUTC);
  time_t tsLocal = mktime(&tmLocal);
  time_t tsLocalOffset = tsLocal - tsBadUTC;
  return tsBadLocal + tsLocalOffset;
}
// Lit le prochain champ numérique de buff à partir de i, jusqu'au premier séparateur de seps (consommé).
// Au-delà de 4 chiffres les suivants sont ignorés : le tampon reste terminé et le séparateur est atteint.
static int parseTimeField(const char *buff, size_t len, size_t &i, const char *seps) {
  char num[5] = {0};
  uint8_t j = 0;
  while(i < len) {
    char ch = buff[i++];
    if(strchr(seps, ch)) break;
    if(isdigit(ch) && j < sizeof(num) - 1) num[j++] = ch;
  }
  return atoi(num);
}
time_t Timestamp::parseUTCTime(const char *buff) {
  struct tm dt;
  dt.tm_wday = 0;
  dt.tm_yday = 0;
  dt.tm_isdst = false;
  size_t i = 0, len = strlen(buff);
  dt.tm_year = parseTimeField(buff, len, i, "-") - 1900;
  dt.tm_mon = parseTimeField(buff, len, i, "-") - 1;
  dt.tm_mday = parseTimeField(buff, len, i, "-Tt");
  dt.tm_hour = parseTimeField(buff, len, i, "-:");
  dt.tm_min = parseTimeField(buff, len, i, "-:");
  dt.tm_sec = parseTimeField(buff, len, i, "-:Z");
  //LOG_DF("Y:%d M:%d D:%d H:%d M:%d S:%d\n", dt.tm_year, dt.tm_mon, dt.tm_mday, dt.tm_hour, dt.tm_min, dt.tm_sec);
  return Timestamp::mkUTCTime(&dt);
}
time_t Timestamp::getUTC(time_t t) {
  tm tmUTC;
  gmtime_r(&t, &tmUTC);
  return mktime(&tmUTC);
}
char * Timestamp::getISOTime() { return this->getISOTime(this->getUTC()); }
char * Timestamp::getISOTime(time_t epoch) {
  struct tm dt;
  localtime_r(&epoch, &dt);
  return this->formatISO(&dt, this->tzOffset());
}
char * Timestamp::formatISO(struct tm *dt, int tz) {
  int tzHrs = floor(tz/100);
  int tzMin = tz - (tzHrs * 100);
  int ms = millis() % 1000;
  snprintf(this->_timeBuffer, sizeof(this->_timeBuffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%s%02d%02d", 
    dt->tm_year + 1900, dt->tm_mon + 1, dt->tm_mday, dt->tm_hour, dt->tm_min, dt->tm_sec, ms, tzHrs < 0 ? "-" : "+", abs(tzHrs), abs(tzMin));
  return this->_timeBuffer;
}
int Timestamp::calcTZOffset(time_t *dt) {
  tm tmLocal, tmUTC;
  gmtime_r(dt, &tmUTC);
  localtime_r(dt, &tmLocal);
  long diff = mktime(&tmLocal) - mktime(&tmUTC);
  if(tmLocal.tm_isdst) diff += 3600;
  // Décalage au format hhmm signé : +05:30 donne 530, -03:30 donne -330 (l'ancien calcul mélangeait secondes et minutes).
  int hrs = (int)(diff / 3600);
  int mins = (int)((labs(diff) % 3600) / 60);
  return hrs * 100 + (diff < 0 ? -mins : mins);
}
int Timestamp::tzOffset() {
  time_t now;
  time(&now);
  return Timestamp::calcTZOffset(&now);
}
