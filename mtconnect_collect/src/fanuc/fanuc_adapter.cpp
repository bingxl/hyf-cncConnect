/*
 * Copyright (c) 2008, AMT – The Association For Manufacturing Technology (“AMT”)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of the AMT nor the
 *       names of its contributors may be used to endorse or promote products
 *       derived from this software without specific prior written permission.
 *
 * DISCLAIMER OF WARRANTY. ALL MTCONNECT MATERIALS AND SPECIFICATIONS PROVIDED
 * BY AMT, MTCONNECT OR ANY PARTICIPANT TO YOU OR ANY PARTY ARE PROVIDED "AS IS"
 * AND WITHOUT ANY WARRANTY OF ANY KIND. AMT, MTCONNECT, AND EACH OF THEIR
 * RESPECTIVE MEMBERS, OFFICERS, DIRECTORS, AFFILIATES, SPONSORS, AND AGENTS
 * (COLLECTIVELY, THE "AMT PARTIES") AND PARTICIPANTS MAKE NO REPRESENTATION OR
 * WARRANTY OF ANY KIND WHATSOEVER RELATING TO THESE MATERIALS, INCLUDING, WITHOUT
 * LIMITATION, ANY EXPRESS OR IMPLIED WARRANTY OF NONINFRINGEMENT,
 * MERCHANTABILITY, OR FITNESS FOR A PARTICULAR PURPOSE. 

 * LIMITATION OF LIABILITY. IN NO EVENT SHALL AMT, MTCONNECT, ANY OTHER AMT
 * PARTY, OR ANY PARTICIPANT BE LIABLE FOR THE COST OF PROCURING SUBSTITUTE GOODS
 * OR SERVICES, LOST PROFITS, LOSS OF USE, LOSS OF DATA OR ANY INCIDENTAL,
 * CONSEQUENTIAL, INDIRECT, SPECIAL OR PUNITIVE DAMAGES OR OTHER DIRECT DAMAGES,
 * WHETHER UNDER CONTRACT, TORT, WARRANTY OR OTHERWISE, ARISING IN ANY WAY OUT OF
 * THIS AGREEMENT, USE OR INABILITY TO USE MTCONNECT MATERIALS, WHETHER OR NOT
 * SUCH PARTY HAD ADVANCE NOTICE OF THE POSSIBILITY OF SUCH DAMAGES.
 */

#include "internal.hpp"
#include "fanuc_adapter.hpp"
#ifndef CNC_MAX_PROGRAMS
#define CNC_MAX_PROGRAMS 100
#endif
#include "minIni.h"
#include <vector>
#include <set>
#include <string>

namespace {
std::string hex_encode(const std::string &in)
{
  static const char *h = "0123456789abcdef";
  std::string out;
  out.reserve(in.size() * 2);
  for (unsigned char c : in) { out.push_back(h[c >> 4]); out.push_back(h[c & 15]); }
  return out;
}
bool hex_decode(const std::string &in, std::string &out)
{
  if (in.size() % 2) return false;
  out.clear(); out.reserve(in.size() / 2);
  auto v = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < in.size(); i += 2) {
    int a = v(in[i]), b = v(in[i + 1]);
    if (a < 0 || b < 0) return false;
    out.push_back((char)((a << 4) | b));
  }
  return true;
}
std::vector<std::string> split_pipe(const std::string &s)
{
  std::vector<std::string> v;
  size_t p = 0;
  while (true) {
    size_t q = s.find('|', p);
    v.push_back(s.substr(p, q == std::string::npos ? std::string::npos : q - p));
    if (q == std::string::npos) break;
    p = q + 1;
  }
  return v;
}
/* Human-readable FOCAS return code for logs and upload errors. */
std::string focas_ret(short ret)
{
  std::string name;
  switch (ret) {
  case EW_OK: name = "EW_OK"; break;
  case EW_BUSY: name = "EW_BUSY"; break;
  case EW_RESET: name = "EW_RESET"; break;
  case EW_FUNC: name = "EW_FUNC"; break;
  case EW_LENGTH: name = "EW_LENGTH"; break;
  case EW_NUMBER: name = "EW_NUMBER"; break;
  case EW_ATTRIB: name = "EW_ATTRIB"; break;
  case EW_DATA: name = "EW_DATA(program exists/invalid data)"; break;
  case EW_NOOPT: name = "EW_NOOPT"; break;
  case EW_PROT: name = "EW_PROT(write protect)"; break;
  case EW_OVRFLOW: name = "EW_OVRFLOW(memory full)"; break;
  case EW_PARAM: name = "EW_PARAM"; break;
  case EW_BUFFER: name = "EW_BUFFER"; break;
  case EW_PATH: name = "EW_PATH"; break;
  case EW_MODE: name = "EW_MODE(cnc mode)"; break;
  case EW_REJECT: name = "EW_REJECT"; break;
  case EW_DTSRVR: name = "EW_DTSRVR"; break;
  case EW_ALARM: name = "EW_ALARM"; break;
  case EW_STOP: name = "EW_STOP"; break;
  case EW_PASSWD: name = "EW_PASSWD"; break;
  case EW_PROTOCOL: name = "EW_PROTOCOL"; break;
  case EW_SOCKET: name = "EW_SOCKET"; break;
  default: name = "EW_UNKNOWN"; break;
  }
  return name + "(ret=" + std::to_string((int)ret) + ")";
}
} // namespace

FanucAdapter::FanucAdapter(int aPort, int aScanDelay) : 
  Adapter(aPort, aScanDelay), 
  mAvail("avail"), mExecution("execution"), mLine("line"),
  mPathFeedrate("pathFeedrate"), 
  mProgram("program"), mBlock("block"), mProgramInfo("programInfo"),
  mMode("mode"), mMessage("message"),
  mEstop("estop"), mPathPosition("pathPosition"),
  mTmmode("tmmode"),
  mServo("servo"), mComms("comms"), mLogic("logic"),

  mMotion("motion"), mSystem("system"), mSpindle("spindle")
{
  /* Alarms */
  addDatum(mMessage);
  addDatum(mEstop);
  addDatum(mServo);
  addDatum(mComms);
  addDatum(mLogic);
  addDatum(mMotion);
  addDatum(mSystem);
  addDatum(mSpindle);

  /* Controller */
  addDatum(mProgramInfo);
  addDatum(mTmmode);

  addDatum(mProgram);
  addDatum(mAvail);
  addDatum(mExecution);
  addDatum(mLine);
  addDatum(mPathFeedrate);
  addDatum(mMode);
  addDatum(mBlock);

  addDatum(mPathPosition);

  mConfigured = mConnected = false;
  mCommentUnknown = false;
  mCommentNextRetry = 0;
  mConnectTimeoutSec = 10;
  mReconnectWaitMs = 5000;
  mCommentRetryMs = 5000;
  mAxisCount = mSpindleCount = mMacroSampleCount = mPMCCount =
               mMacroPathCount = 0;
  mXPathIndex = mYPathIndex = mZPathIndex = -1;
  mProgListen = (intptr_t)INVALID_SOCKET;
  mProgInit = false;
  mAvail.unavailable();
}

FanucAdapter::~FanucAdapter()
{
  int i;
  for (i = 0; i < mAxisCount; i++)
  {
    delete mAxisAct[i];
    delete mAxisCom[i];
    delete mAxisLoad[i];
    delete mAxisTravel[i];
    delete mAxisOverheat[i];
    delete mAxisServo[i];
  }

  for (i = 0; i < mSpindleCount; i++)
  {
    delete mSpindleSpeed[i];
    delete mSpindleLoad[i];
  }
  
  closeProgramControl();
  disconnect();
}

void FanucAdapter::initialize(int aArgc, const char *aArgv[])
{
  MTConnectService::initialize(aArgc, aArgv);
  mDeviceIP = aArgv[0];
  mDevicePort = atoi(aArgv[1]);  

  /* SHDR port comes from the command line via main() -> FanucAdapter(shdrPort).
     Keep a defensive fallback for "run <ip> <focas-port> <shdr-port>" where
     initialize() receives argc-2, so the shdr port is aArgv[2] when aArgc >= 3. */
  if (aArgc >= 3)
    mPort = atoi(aArgv[2]);
}

void FanucAdapter::start()
{
  initProgramControl();
  startServer();
}

void FanucAdapter::stop()
{
  closeProgramControl();
  stopServer();
}

void FanucAdapter::initProgramControl()
{
  if (mProgInit) return;
  /* startServer() (which constructs Server and calls WSAStartup) has not run yet. */
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    printf("[program] WSAStartup failed\n");
    return;
  }
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) { printf("[program] control socket failed\n"); return; }
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((u_short)(mPort + 1000));
  if (bind(s, (sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
    printf("[program] control bind 127.0.0.1:%d failed (%d)\n", mPort + 1000, WSAGetLastError());
    closesocket(s);
    return;
  }
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
  mProgListen = (intptr_t)s;
  mProgInit = true;
  printf("[program] control listening on 127.0.0.1:%d\n", mPort + 1000);
}

void FanucAdapter::closeProgramControl()
{
  if (mProgInit && mProgListen != (intptr_t)INVALID_SOCKET) {
    closesocket((SOCKET)mProgListen);
  }
  mProgListen = (intptr_t)INVALID_SOCKET;
  mProgInit = false;
}

void FanucAdapter::pollBackground()
{
  if (!mProgInit) return;
  for (;;) {
    SOCKET c = accept((SOCKET)mProgListen, nullptr, nullptr);
    if (c == INVALID_SOCKET) break;
    DWORD tv = 1000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    std::string req;
    char buf[4096];
    while (req.size() < 8 * 1024 * 1024) {
      int n = recv(c, buf, sizeof(buf), 0);
      if (n <= 0) break;
      req.append(buf, n);
      if (req.find('\n') != std::string::npos) break;
    }
    size_t nl = req.find('\n');
    if (nl != std::string::npos) req.resize(nl);
    if (!req.empty() && req.back() == '\r') req.pop_back();
    std::string resp = handleProgramCommand(req);
    resp.push_back('\n');
    size_t off = 0;
    while (off < resp.size()) {
      int n = send(c, resp.data() + off, (int)std::min<size_t>(resp.size() - off, 65536), 0);
      if (n <= 0) break;
      off += (size_t)n;
    }
    shutdown(c, SD_SEND);
    closesocket(c);
  }
}

std::string FanucAdapter::handleProgramCommand(const std::string &line)
{
  if (!mConnected) return "ERR|OFFLINE|machine not connected";
  std::vector<std::string> f = split_pipe(line);
  if (f.empty()) return "ERR|BAD|empty";
  const std::string &cmd = f[0];

  short cur = 0, paths = 0;
  if (cnc_getpath(mFlibhndl, &cur, &paths) != EW_OK)
    return "ERR|PATH|cnc_getpath failed";
  if (cmd == "PING") return "OK|PONG";
  if (cmd == "STATUS") {
    ODBST st;
    memset(&st, 0, sizeof(st));
    if (cnc_statinfo(mFlibhndl, &st) != EW_OK) return "ERR|FOCAS|cnc_statinfo failed";
    long curprog = 0;
    ODBPRO pro;
    memset(&pro, 0, sizeof(pro));
    if (cnc_rdprgnum(mFlibhndl, &pro) == EW_OK) curprog = pro.data;
    int alarm = 0;
    ODBALM alm;
    memset(&alm, 0, sizeof(alm));
    if (cnc_alarm(mFlibhndl, &alm) == EW_OK) alarm = alm.data ? 1 : 0;
    char b[160];
    _snprintf(b, sizeof(b), "OK|%d|%d|%d|%ld|%d",
              (int)st.run, (int)st.aut, (int)st.emergency, curprog, alarm);
    return b;
  }
  if (cmd == "LIST_PATHS") {
    char b[64];
    _snprintf(b, sizeof(b), "OK|%d|%d", (int)cur + 1, (int)paths);
    return b;
  }

  if (f.size() < 3) return "ERR|BAD|missing path";
  int path = atoi(f[1].c_str());
  if (path < 1 || path > paths) return "ERR|PATH|invalid path";
  if (cnc_setpath(mFlibhndl, (short)(path - 1)) != EW_OK)
    return "ERR|PATH|cnc_setpath failed";

  std::string out;
  auto restore = [&]() -> bool {
    if (cnc_setpath(mFlibhndl, cur) == EW_OK) return true;
    printf("[program] restore path failed; marking connection unavailable\n");
    disconnect();
    return false;
  };
  /* Probe directory for a program number (used to distinguish not-found). */
  auto dir_has_prog = [&](long prog) -> int {
    long top = prog;
    PRGDIR3 d[4];
    memset(d, 0, sizeof(d));
    short cnt = 4;
    short r = cnc_rdprogdir3(mFlibhndl, 2, &top, &cnt, d);
    if (r == EW_OK) {
      for (short i = 0; i < cnt && i < 4; i++)
        if (d[i].number == prog) return 1;
      return 0;
    }
    return -1;
  };

  if (cmd == "LIST_DIR") {
    long start = f.size() > 2 ? atol(f[2].c_str()) : 0;
    int want = f.size() > 3 ? atoi(f[3].c_str()) : 100;
    if (want <= 0 || want > 100) want = 100;
    std::vector<std::string> rows;
    long next_top = 0;
    bool more = false;
    long top = start;
    PRGDIR3 dir[100];
    memset(dir, 0, sizeof(dir));
    short count = (short)want;
    short ret = cnc_rdprogdir3(mFlibhndl, 2, &top, &count, dir);
    if (ret == EW_BUSY) { Sleep(50); top = start; count = (short)want; memset(dir, 0, sizeof(dir));
      ret = cnc_rdprogdir3(mFlibhndl, 2, &top, &count, dir); }
    if (ret == EW_OK) {
      if (count > want) count = (short)want;
      for (short i = 0; i < count; i++) {
        char num[32], len[32];
        _snprintf(num, sizeof(num), "%ld", dir[i].number);
        _snprintf(len, sizeof(len), "%ld", dir[i].length);
        std::string cmt(dir[i].comment, strnlen(dir[i].comment, sizeof(dir[i].comment)));
        rows.push_back(std::string(num) + ":" + len + ":" + hex_encode(cmt));
      }
      if (count >= want && count > 0) {
        next_top = dir[count - 1].number + 1;
        more = next_top > start;
      }
    } else {
      /* Old controllers: cnc_rdprogdir2 uses a 16-bit start index. */
      PRGDIR2 dir2[100];
      memset(dir2, 0, sizeof(dir2));
      short top2 = (short)start;
      short count2 = (short)want;
      short ret2 = cnc_rdprogdir2(mFlibhndl, 2, &top2, &count2, dir2);
      if (ret2 == EW_BUSY) { Sleep(50); top2 = (short)start; count2 = (short)want;
        memset(dir2, 0, sizeof(dir2));
        ret2 = cnc_rdprogdir2(mFlibhndl, 2, &top2, &count2, dir2); }
      if (ret2 != EW_OK) {
        restore();
        return "ERR|FOCAS|cnc_rdprogdir failed";
      }
      if (count2 > want) count2 = (short)want;
      for (short i = 0; i < count2; i++) {
        char num[32], len[32];
        _snprintf(num, sizeof(num), "%ld", (long)dir2[i].number);
        _snprintf(len, sizeof(len), "%ld", dir2[i].length);
        std::string cmt(dir2[i].comment, strnlen(dir2[i].comment, sizeof(dir2[i].comment)));
        rows.push_back(std::string(num) + ":" + len + ":" + hex_encode(cmt));
      }
      if (count2 >= want && count2 > 0) {
        next_top = start + count2;
        more = true;
      }
    }
    if (!restore()) return "ERR|PATH|restore path failed";
    out = "OK|" + std::to_string(rows.size()) + "|" +
          std::to_string(more ? next_top : 0) + "|" +
          std::to_string(more ? 1 : 0) + "|";
    for (size_t i = 0; i < rows.size(); i++) {
      if (i) out.push_back(';');
      out += rows[i];
    }
    return out;
  }

  if (cmd == "READ") {
    long prog = atol(f[2].c_str());
    if (prog <= 0 || prog > 32767) { restore(); return "ERR|BAD|program number out of range"; }
    short ret = cnc_upstart(mFlibhndl, (short)prog);
    if (ret == EW_BUSY) { Sleep(50); ret = cnc_upstart(mFlibhndl, (short)prog); }
    if (ret != EW_OK) {
      int exists = dir_has_prog(prog);
      restore();
      if (exists == 0) return "ERR|NOTFOUND|program O" + std::to_string(prog) + " not found";
      return "ERR|FOCAS|cnc_upstart failed";
    }
    std::string data;
    int empty = 0;
    for (;;) {
      ODBUP up;
      memset(&up, 0, sizeof(up));
      unsigned short len = sizeof(up.data);
      ret = cnc_upload(mFlibhndl, &up, &len);
      if (ret == EW_RESET) break;
      if (ret != EW_OK) {
        cnc_upend(mFlibhndl);
        restore();
        return "ERR|FOCAS|cnc_upload failed";
      }
      if (len == 0) { if (++empty > 3) break; continue; }
      empty = 0;
      if (len > sizeof(up.data)) len = sizeof(up.data);
      data.append(up.data, len);
      if (data.size() > 8 * 1024 * 1024) break;
    }
    cnc_upend(mFlibhndl);
    if (!restore()) return "ERR|PATH|restore path failed";
    return "OK|" + hex_encode(data);
  }

  if (cmd == "WRITE") {
    if (f.size() < 4) { restore(); return "ERR|BAD|missing data"; }
    long prog = atol(f[2].c_str());
    if (prog <= 0 || prog > 32767) { restore(); return "ERR|BAD|program number out of range"; }
    std::string data;
    if (!hex_decode(f[3], data)) { restore(); return "ERR|BAD|bad hex"; }
    if (data.empty() || data.size() > 8 * 1024 * 1024) { restore(); return "ERR|BAD|bad size"; }
    /* FOCAS rejects an existing program number at cnc_dwnend (EW_DATA).
       The caller has already backed the old program up before sending WRITE. */
    int exists = dir_has_prog(prog);
    if (exists < 0) { restore(); return "ERR|FOCAS|cannot check existing program before write"; }
    if (exists == 1) {
      short dr = cnc_delete(mFlibhndl, (short)prog);
      if (dr == EW_BUSY) { Sleep(50); dr = cnc_delete(mFlibhndl, (short)prog); }
      printf("[program] WRITE prog=%ld delete existing program -> %s\n", prog, focas_ret(dr).c_str());
      fflush(stdout);
      if (dr != EW_OK) {
        restore();
        return "ERR|FOCAS|delete existing program failed: " + focas_ret(dr);
      }
    }
    short ret = cnc_dwnstart(mFlibhndl);
    if (ret == EW_BUSY) { Sleep(50); ret = cnc_dwnstart(mFlibhndl); }
    if (ret != EW_OK) {
      printf("[program] WRITE prog=%ld size=%u dwnstart -> %s\n", prog, (unsigned)data.size(), focas_ret(ret).c_str());
      fflush(stdout);
      restore();
      return "ERR|FOCAS|cnc_dwnstart failed: " + focas_ret(ret);
    }
    size_t off = 0;
    short send_ret = EW_OK;
    while (off < data.size()) {
      short chunk = (short)((data.size() - off > 256) ? 256 : (data.size() - off));
      ret = cnc_download(mFlibhndl, &data[off], chunk);
      if (ret == EW_BUSY) { Sleep(50); ret = cnc_download(mFlibhndl, &data[off], chunk); }
      if (ret == EW_RESET) { send_ret = ret; break; }
      /* cnc_download reports delayed errors; cnc_dwnend returns the final result. */
      if (ret != EW_OK && send_ret == EW_OK) send_ret = ret;
      off += (size_t)chunk;
    }
    short end_ret = cnc_dwnend(mFlibhndl);
    for (int i = 0; end_ret == EW_BUSY && i < 5; i++) { Sleep(100); end_ret = cnc_dwnend(mFlibhndl); }
    printf("[program] WRITE prog=%ld size=%u download=%s dwnend=%s\n",
           prog, (unsigned)data.size(), focas_ret(send_ret).c_str(), focas_ret(end_ret).c_str());
    fflush(stdout);
    if (end_ret != EW_OK) {
      restore();
      std::string e = "cnc_dwnend failed: " + focas_ret(end_ret);
      if (send_ret != EW_OK) e += " [download: " + focas_ret(send_ret) + "]";
      return "ERR|UNKNOWN|" + e;
    }
    if (!restore()) return "ERR|PATH|restore path failed";
    return "OK|" + std::to_string(data.size());
  }

  restore();
  return "ERR|BAD|unknown command";
}

void FanucAdapter::gatherDeviceData()
{
  if (!mConnected)
    connect();
  else
  {
    getPositions();
    getAxisLoad();
    getSpindleLoad();
    getStatus();
    getMessages();
    getMacros();
    getPMC();
    getParams();

  }
}

void FanucAdapter::disconnect()
{
  if (mConnected)
  {
    printf("Machine has disconnected. Releasing Resources\n");
    cnc_freelibhndl(mFlibhndl);  
    mConnected = false;
    unavailable();
  }
}

void FanucAdapter::configSpindleNames()
{
  ODBSPDLNAME spindles[MAX_SPINDLE];
  mSpindleCount = MAX_SPINDLE;
  short ret = cnc_rdspdlname(mFlibhndl, &mSpindleCount, spindles);
  if (ret == EW_OK)
  {
    int i = 0;
    for (i = 0; i < mSpindleCount; i++)
    {
      printf("Spindle %d : %c%c%c\n", i, spindles[i].name, spindles[i].suff1, spindles[i].suff2);
      char name[12];
      int j = 0;
      name[j++] = spindles[i].name;
      if (spindles[i].suff1 > 0)
        name[j++] =  spindles[i].suff1;
      name[j] = '\0';

      char *cp = name + j;
      strcpy(cp, "speed");
      mSpindleSpeed[i] = new Sample(name);
      addDatum(*mSpindleSpeed[i]);
      strcpy(cp, "load");
      mSpindleLoad[i] = new Sample(name); 
      addDatum(*mSpindleLoad[i]);
    }
  }
  else
  {
    printf("Failed to get splindle names: %d\n", ret);
  }
}


void FanucAdapter::configAxesNames()
{
  ODBAXISNAME axes[MAX_AXIS];
  mAxisCount = MAX_AXIS;
  short ret = cnc_rdaxisname(mFlibhndl, &mAxisCount, axes);
  if (ret == EW_OK)
  {
    int i = 0;
    for (i = 0; i < mAxisCount; i++)
    {
      printf("Axis %d : %c%c\n", i, axes[i].name, axes[i].suff);
      char name[12];
      int j = 0;
      name[j++] = axes[i].name;
      if (axes[i].suff > 0)
        name[j++] =  axes[i].suff;
      name[j] = '\0';

      if (axes[i].name == 'X' && (axes[i].suff == 0 || mXPathIndex == -1))
        mXPathIndex = i;
      else if (axes[i].name == 'Y' && (axes[i].suff == 0 || mYPathIndex == -1))
        mYPathIndex = i;
      else if (axes[i].name == 'Z' && (axes[i].suff == 0 || mZPathIndex == -1))
        mZPathIndex = i;

      char *cp = name + j;
      strcpy(cp, "act");
      mAxisAct[i] = new Sample(name);
      addDatum(*mAxisAct[i]);
      strcpy(cp, "com");
      mAxisCom[i] = new Sample(name); 
      addDatum(*mAxisCom[i]);
      strcpy(cp, "load");
      mAxisLoad[i] = new Sample(name); 
      addDatum(*mAxisLoad[i]);
      strcpy(cp, "travel");
      
      mAxisTravel[i] = new Condition(name);
      addDatum(*mAxisTravel[i]);
      strcpy(cp, "overtemp");
      mAxisOverheat[i] = new Condition(name);
      addDatum(*mAxisOverheat[i]);
      strcpy(cp, "servo");
      mAxisServo[i] = new Condition(name);
      addDatum(*mAxisServo[i]);

      mAxisDivisor[i] = 1.0;

    }
  }
  else
  {
    printf("Failed to get axis names: %d\n", ret);
    exit(999);
  }

  short count, inprec[MAX_AXIS], outprec[MAX_AXIS];
  ret = cnc_getfigure(mFlibhndl, 0, &count, inprec, outprec);
  if (ret == EW_OK)
  {
    for (int i = 0; i < count; i++)
      mAxisDivisor[i] = pow((long double) 10.0, (long double) inprec[i]);
  }
  else
  {
    printf("Failed to get axis scale: %d\n", ret);
  }
}

void FanucAdapter::configMacrosAndPMC()
{
  static char *ini_file = "adapter.ini";
          
  // Read adapter.ini to get additional macro variables and
  // PMC registers
  char name[100];
  int idx;
  const static char *sDigits = "0123456789";

  mMacroMin = 99999;
  mMacroMax = 0;
          
  // First look for macro variables
  for (idx = 0;
       ini_getkey("macros", idx, name, sizeof(name), ini_file) > 0 &&
             idx < MAX_MACROS;
       idx++)
  {
    char numbers[256];
    ini_gets("macros", name, "", numbers, 256, ini_file);
    if (numbers[0] == '[')
    {
      // We have a path macro.
      int x, y, z;
      char *cp = numbers + 1, *n;
      x = strtol(cp, &n, 10);
      if (cp == n)
        continue;
      cp = n;
      y = strtol(cp, &n, 10);
      if (cp == n)
        continue;
      cp = n;
      z = strtol(cp, &n, 10);
      if (cp == n)
        continue;
      
      int i = mMacroPathCount++;
      mMacroPath[i] = new MacroPathPosition(name, x, y, z);
      addDatum(*mMacroPath[i]);

      printf("Adding path macro '%s' at location %d %d %d\n", name, x, y, z);

      if (x > mMacroMax) mMacroMax = x;
      if (x < mMacroMin) mMacroMin = x;
      if (y > mMacroMax) mMacroMax = y;
      if (y < mMacroMin) mMacroMin = y;
      if (z > mMacroMax) mMacroMax = z;
      if (z < mMacroMin) mMacroMin = z;
    }
    else
    {
      char *cp = numbers, *n;
      long v = strtol(cp, &n, 10);
      if (cp == n)
        continue;
      int i = mMacroSampleCount++;
      mMacroSample[i] = new MacroSample(name, v);
      addDatum(*mMacroSample[i]);

      printf("Adding sample macro '%s' at location %d\n", name, v);
      
      if (v > mMacroMax) mMacroMax = v;
      if (v < mMacroMin) mMacroMin = v;
    }
    
    
  }

  for (idx = 0;
       ini_getkey("pmc", idx, name, sizeof(name), ini_file) > 0 &&
             idx < MAX_PMC;
       idx++)
  {
    long v = ini_getl("pmc", name, 0, ini_file);
    mPMCVariable[idx] = new IntEvent(name);
    mPMCAddress[idx] = v;

    addDatum(*mPMCVariable[idx]);

    printf("Adding pmc '%s' at location %d\n", name, v);
  }
  mPMCCount = idx;

  /* CNC parameters ([params], e.g. part count total param #6712) */
  mParamCount = 0;
  for (idx = 0;
       ini_getkey("params", idx, name, sizeof(name), ini_file) > 0 &&
             idx < MAX_PMC;
       idx++)
  {
    long v = ini_getl("params", name, 0, ini_file);
    mParamSample[mParamCount] = new Sample(name);
    mParamNo[mParamCount] = (int)v;
    addDatum(*mParamSample[mParamCount]);
    printf("Adding param '%s' at #%d\n", name, v);
    mParamCount++;
  }
}

void FanucAdapter::getParams()
{
  for (int i = 0; i < mParamCount; i++)
  {
    IODBPSD buf;
    short ret = cnc_rdparam(mFlibhndl, mParamNo[i], 0, sizeof(buf), &buf);
    if (ret == EW_OK)
      mParamSample[i]->setValue((double)buf.u.ldata);
    else
      printf("Could not retrieve parameter %d for %s: %d\n",
             mParamNo[i], mParamSample[i]->getName(), ret);
  }
}

void FanucAdapter::configure()
{
  if (mConfigured || !mConnected)
    return;

  printf("Configuring...\n");
  cnc_sysinfo(mFlibhndl, &mInfo);

  configAxesNames();
  configSpindleNames();
  configMacrosAndPMC();

  mConfigured = true;
          
}

void FanucAdapter::connect()
{
  if (mConnected)
    return;
          
  printf("Connecting to Machine at %s and port %d\n", mDeviceIP, mDevicePort);
  short ret = ::cnc_allclibhndl3(mDeviceIP, mDevicePort, mConnectTimeoutSec, &mFlibhndl);
  printf("Result: %d\n", ret);
  if (ret == EW_OK) 
  {
    mConnected = true;
    if (!mConfigured) configure();
    
    mAvail.available();

    // Set all conditions to normal
    mServo.setValue(Condition::eNORMAL);
    mComms.setValue(Condition::eNORMAL);
    mLogic.setValue(Condition::eNORMAL);
    mMotion.setValue(Condition::eNORMAL);
    mSystem.setValue(Condition::eNORMAL);
    mSpindle.setValue(Condition::eNORMAL);

    for (int i = 0; i < mAxisCount; i++)
    {
      mAxisTravel[i]->setValue(Condition::eNORMAL);
      mAxisOverheat[i]->setValue(Condition::eNORMAL);
      mAxisServo[i]->setValue(Condition::eNORMAL);
    }
    
  }
  else
  {
    mConnected = false;
    unavailable();
    Sleep(mReconnectWaitMs);
  }  
}

void FanucAdapter::reconnect()
{
  if (mConnected)
  {
    cnc_freelibhndl(mFlibhndl);  
    mConnected = false;

    connect();
  }
}

void FanucAdapter::getPositions()
{
  if (!mConnected)
    return;

  ODBDY2 dyn;
  short ret = cnc_rddynamic2(mFlibhndl, -1, sizeof(dyn), &dyn);
  if (ret == EW_OK)
  {
    for (int i = 0; i < mAxisCount; i++)
      mAxisAct[i]->setValue(dyn.pos.faxis.machine[i] / mAxisDivisor[i]);
    
    mPathPosition.setValue(dyn.pos.faxis.absolute[mXPathIndex] / mAxisDivisor[mXPathIndex],
                           dyn.pos.faxis.absolute[mYPathIndex] / mAxisDivisor[mYPathIndex],
                           dyn.pos.faxis.absolute[mZPathIndex] / mAxisDivisor[mZPathIndex]);
    
    char buf[32];
    mProgramNum = dyn.prgnum;
    sprintf(buf, "%d.%d", dyn.prgmnum, dyn.prgnum);
    if (mProgram.setValue(buf))
      getHeader();

    /* 注释读取失败(UNKNOWN)时定时重试，避免一直缓存到换程序才恢复 */
    if (mCommentUnknown && GetTickCount() >= mCommentNextRetry)
      getHeader();
            
    mPathFeedrate.setValue(dyn.actf);
    if (mSpindleCount > 0)
      mSpindleSpeed[0]->setValue(dyn.acts);
            
    /* Get the commanded positions *
       ODBMDL ModalData;
       ret = cnc_modal(mFlibhndl, -3, 1, &ModalData);
       if (ret == EW_OK)
       {
       for (int i = 0; i < mAxisCount; i++)
       mAxisCom[i]->setValue(ModalData.modal.raux2[i].aux_data / mAxisDivisor[i]);
       }
    */

    
    getCondition(dyn.alarm);
  }
  else
  {
    disconnect();
  }

  /* Only works on 15i... 
  ODB3DHDL tooltip[2] ;
  ret = cnc_rd3dtooltip(mFlibhndl, tooltip);
  if (ret == EW_OK)
  {
    // Set Path position
    printf("%d %d %d : %d %d %d\n", tooltip[0].axes[0], tooltip[0].axes[1],
           tooltip[0].axes[2], tooltip[0].data[0], tooltip[0].data[1], tooltip[0].data[2]);
  }
  */
}

void FanucAdapter::getStatus()
{
  if (!mConnected)
    return;

  ODBST status;
  int ret = cnc_statinfo(mFlibhndl, &status);
  if (ret == EW_OK)
  {
    mTmmode.setValue(status.tmmode);

    if (status.aut == 5 || status.aut == 6) // other than no selection

      mMode.setValue(ControllerMode::eMANUAL);
    else if (status.aut == 0) // MDI for aut
      mMode.setValue(ControllerMode::eMANUAL_DATA_INPUT);
    else // Other than MDI and Manual
      mMode.setValue(ControllerMode::eAUTOMATIC);
              
    if (status.run == 3) // STaRT
      mExecution.setValue(Execution::eACTIVE);
    else 
    {
      if (status.run == 2 || status.run == 4 || status.motion == 2 || status.mstb != 0) // HOLD or motion is Wait
        mExecution.setValue(Execution::eINTERRUPTED);
      else if (status.run == 0) // STOP
        mExecution.setValue(Execution::eSTOPPED);
      else
        mExecution.setValue(Execution::eREADY);
    }
    if (status.emergency == 1)
      mEstop.setValue(EmergencyStop::eTRIGGERED);
    else
      mEstop.setValue(EmergencyStop::eARMED);

    char buf[1024];
    unsigned short len = sizeof(buf);
    short num;
    ret = cnc_rdexecprog(mFlibhndl, (unsigned short*) &len, &num, buf);
    if (ret == EW_OK)
    {
      buf[len] = '\0';
      for (int i = 0; i < len; i++)
      {
        if (buf[i] == '\n')
        {
          buf[i] = '\0';
          break;
        }
      }
              
      mBlock.setValue(buf);
      mLine.setValue(num);
    }
  }
  else
  {
    disconnect();
  }
}

void FanucAdapter::getMacros()
{
  if (mMacroSampleCount == 0 && mMacroPathCount == 0)
    return;
  
  // For now we assume they are close in range. If this proves to not
  // be true, we will have to get more creative.
  IODBMR *macros = new IODBMR[mMacroMax - mMacroMin];
  short ret = cnc_rdmacror(mFlibhndl, mMacroMin, mMacroMax, 
                           sizeof(IODBMR) * (mMacroMax - mMacroMin + 1),
                           macros);
  
  if (ret == EW_OK) {
    for (int i = 0; i < mMacroSampleCount; i++)
    {
      int off = mMacroSample[i]->getNumber() - mMacroMin;
      if (macros->data[off].mcr_val != 0 || macros->data[off].dec_val != -1)
      {
        mMacroSample[i]->setValue(((double) macros->data[off].mcr_val) /
                            pow(10.0, macros->data[off].dec_val));
      }
    }
    for (int i = 0; i < mMacroPathCount; i++)
    {
      int x = mMacroPath[i]->getX() - mMacroMin;
      int y = mMacroPath[i]->getY() - mMacroMin;
      int z = mMacroPath[i]->getZ() - mMacroMin;
      
      if ((macros->data[x].mcr_val != 0 || macros->data[x].dec_val != -1) &&
          (macros->data[y].mcr_val != 0 || macros->data[y].dec_val != -1) &&
          (macros->data[z].mcr_val != 0 || macros->data[z].dec_val != -1))
      {
        mMacroPath[i]->setValue(((double) macros->data[x].mcr_val) /
                                  pow(10.0, macros->data[x].dec_val),
                                ((double) macros->data[y].mcr_val) /
                                  pow(10.0, macros->data[y].dec_val),
                                ((double) macros->data[z].mcr_val) /
                                  pow(10.0, macros->data[z].dec_val));
      }
    }
  }
  else
  {
    printf("Could not read macro variables: %d\n", ret);
  }

  delete[] macros;
}

void FanucAdapter::getPMC()
{
  for (int i = 0; i < mPMCCount; i++)
  {
    IODBPMC buf;
    short ret = pmc_rdpmcrng(mFlibhndl, 0 /* G */, 0 /* byte */,
                             mPMCAddress[i], mPMCAddress[i], 8 + 1,
                             &buf);
    if (ret == EW_OK)
    {
      if (buf.u.cdata[0] < 0)
        mPMCVariable[i]->setValue(-buf.u.cdata[0] - 1);
      else
        mPMCVariable[i]->setValue(buf.u.cdata[0]);
    }
    else
    {
      printf("Could not retrieve PMC data at %d for %s: %d\n",
             mPMCAddress[i], mPMCVariable[i]->getName(), ret);
    }
  }
}

void FanucAdapter::getMessages()
{
  if (!mConnected)
    return;
          
  OPMSG messages[6];
  int ret = cnc_rdopmsg(mFlibhndl, 0, 6 + 256, messages);
  if (ret == EW_OK && messages->datano != -1)
  {
    char buf[32];
    sprintf(buf, "%04", messages->datano);
    mMessage.setValue(messages->data, buf);
  }
}

Condition *FanucAdapter::translateAlarmNo(long aNum, int aAxis)
{
  switch(aNum) 
  {
  case 0: // Parameter Switch Off
    return &mLogic;

  case 2: // I/O
  case 7: // Data I/O
    return &mComms;

  case 4: // Overtravel
    if (aAxis > 0)
      return mAxisTravel[aAxis - 1];
    else
      return &mSystem;

  case 5: // Overheat
    if (aAxis > 0)
      return mAxisOverheat[aAxis - 1];
    else
      return &mSystem;

  case 6: // Servo
    if (aAxis > 0)
      return mAxisServo[aAxis - 1];
    else
      return &mServo;

  case 12: // Background P/S
  case 3: // Forground P/S
  case 8: // Macro
    return &mMotion;

  case 9: // Spindle
    return &mSpindle;
    
  case 19: // PMC
    return &mLogic;
    
  default: // 10, 11, 13, 15.
    return &mSystem;
  }

  return NULL;
}

void FanucAdapter::getCondition(long aAlarm)
{
  if (aAlarm != 0) 
  {
    for (int i = 0; i < 31; i++) 
    {
      if (aAlarm & (0x1 << i))
      {
        ODBALMMSG2 alarms[MAX_AXIS];
        short num = MAX_AXIS;
        
        short ret = cnc_rdalmmsg2(mFlibhndl, i, &num, alarms);
        if (ret != EW_OK)
          continue;

        for (int j = 0; j < num; j++) 
        {
          ODBALMMSG2 &alarm = alarms[j];
          char num[16];
          
          Condition *cond = translateAlarmNo(i, alarm.axis);
          if (cond == NULL)
            continue;

          sprintf(num, "%d", alarm.alm_no);
          if (cond->setValue(Condition::eFAULT, alarm.alm_msg, num))
                mActiveConditions.add(cond);
        }
      }
    }       
  } else {
    ConditionList::Iterator it = mActiveConditions.begin();
    while(!it.end())
    {
      Condition *cond = it;
      cond->setValue(Condition::eNORMAL);
      it.remove();
    }
  }
}

void FanucAdapter::getAxisLoad()
{
  if (!mConnected)
    return;

  ODBSVLOAD load[MAX_AXIS];
  short num = MAX_AXIS;
  short ret = cnc_rdsvmeter(mFlibhndl, &num, load);
  if (ret == EW_OK) {
    if (num > mAxisCount)
    {
      printf("Error: Axis load has more axes than names: %d > %d\n",
             num, mSpindleCount);
      return;
    }
            
    for (int i = 0; i < mAxisCount; i++)
      mAxisLoad[i]->setValue(load[i].svload.data /pow((long double) 10.0,
                                                      (long double) load[0].svload.dec));
  }
}

void FanucAdapter::getSpindleLoad()
{
  if (!mConnected)
    return;

  ODBSPLOAD load[4];
  short num = MAX_AXIS;
  short ret = cnc_rdspmeter(mFlibhndl, 0, &num, load);
  if (ret == EW_OK) {
    if (num > mSpindleCount)
    {
      printf("Error: spindle load has more spindles than names: %d > %d\n",
             num, mSpindleCount);
      return;
    }
          
    for (int i = 0; i < num; i ++)
      mSpindleLoad[i]->setValue(load[i].spload.data / pow( (long double) 10.0,
                                                           ( long double) load[i].spload.dec));
  }
}

int FanucAdapter::getProgramComment(char *out, int size)
{
  /* Fast path: cnc_rdprogdir3(top=program number) returns the target
     program directory entry (incl. comment) in a single call (~100ms).
     Fallback: paged scan with cnc_rdprogdir2 for old controllers. */
  PRGDIR3 dir[4];
  short ret, count;
  long top;
  int attempts = 0;

  if (!out || size <= 0 || mProgramNum <= 0) return -1;
  out[0] = 0;

  for (;;) {
    top = mProgramNum;
    count = 4;
    memset(dir, 0, sizeof(dir));
    ret = cnc_rdprogdir3(mFlibhndl, 2, &top, &count, dir);
    if (ret == EW_BUSY && ++attempts < 8) { Sleep(100); continue; }
    if (ret != EW_OK) break;
    if (count <= 0) break;
    if (count > 4) count = 4;
    for (short i = 0; i < count; i++) {
      if (dir[i].number == mProgramNum) {
        _snprintf(out, size, "%s", dir[i].comment);
        if (size > 0) out[size - 1] = 0;
        return 0;
      }
    }
    break;
  }

  /* Fallback: paged scan (old controllers). */
  {
    PRGDIR2 dir2[CNC_MAX_PROGRAMS];
    short ret2, i, count2, top2 = 0;
    attempts = 0;
    for (;;) {
      count2 = CNC_MAX_PROGRAMS;
      ret2 = cnc_rdprogdir2(mFlibhndl, 2, &top2, &count2, dir2);
      if (ret2 == EW_BUSY && ++attempts < 8) { Sleep(100); continue; }
      if (ret2 != EW_OK) return -1;
      if (count2 <= 0) return -1;
      if (count2 > CNC_MAX_PROGRAMS) count2 = CNC_MAX_PROGRAMS;
      for (i = 0; i < count2; i++) {
        if (dir2[i].number == (short)mProgramNum) {
          _snprintf(out, size, "%s", dir2[i].comment);
          if (size > 0) out[size - 1] = 0;
          return 0;
        }
      }
      if (count2 < CNC_MAX_PROGRAMS) return -1;
      top2 += count2;
      if (top2 > 32000) return -1;
    }
  }
}

void FanucAdapter::getHeader()
{
  char comment[64];
  mCommentUnknown = false;

  if (!mConnected || mProgramNum <= 0)
    return;

  if (getProgramComment(comment, sizeof(comment)) == 0)
    mProgramInfo.setValue(comment);
  else
  {
    mProgramInfo.setValue("UNKNOWN");
    mCommentUnknown = true;
    mCommentNextRetry = GetTickCount() + mCommentRetryMs;
  }
}
