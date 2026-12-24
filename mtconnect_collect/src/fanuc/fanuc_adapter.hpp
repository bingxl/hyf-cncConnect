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

#ifndef FANUC_ADAPTER_HPP
#define FANUC_ADAPTER_HPP

#include "adapter.hpp"
#include "device_datum.hpp"
#include "condition_list.hpp"
#include "service.hpp"
#include "Fwlib32.h"
#include <string>
#include <cstdint>

#define MAX_MACROS 32
#define MAX_PMC 32

class MacroSample : public Sample 
{
protected:
  int mNumber;

public:
  MacroSample(const char *aName, int aNum) :
    Sample(aName), mNumber(aNum) {}
  int getNumber() { return mNumber; }
};

class MacroPathPosition : public PathPosition 
{
protected:
  int mX;
  int mY;
  int mZ;

public:
  MacroPathPosition(const char *aName, int aX, int aY, int aZ) :
    PathPosition(aName), mX(aX), mY(aY), mZ(aZ) {}
  int getX() { return mX; }
  int getY() { return mY; }
  int getZ() { return mZ; }
};
  
/* 
 * Provides a connection to the data available from the FANUC Focus library.
 */
class FanucAdapter : public Adapter, public MTConnectService 
{
protected:
  /* Define all the data values here */

  /* Conditions */
  Condition mServo;
  Condition mComms;
  Condition mLogic;
  Condition mMotion;
  Condition mSystem;
  Condition mSpindle;
  
  /* Events */
  EmergencyStop mEstop;
  Message mMessage;
  
  Availability mAvail;
  Execution mExecution;
  IntEvent mLine; 
  ControllerMode mMode;
  IntEvent mTmmode;

  Event mProgram;
  Event mProgramInfo;
  Event mBlock;

  /* Macro variables */
  MacroSample         *mMacroSample[MAX_MACROS];
  MacroPathPosition   *mMacroPath[MAX_MACROS];
  int       mMacroMin;
  int       mMacroMax;
  int       mMacroSampleCount;
  int       mMacroPathCount;
    
  /* Macro variables */
  IntEvent *mPMCVariable[MAX_PMC];
  int       mPMCAddress[MAX_PMC];
  int       mPMCCount;

  /* CNC parameters ([params] in adapter.ini, e.g. part count total #6712) */
  Sample   *mParamSample[MAX_PMC];
  int       mParamNo[MAX_PMC];
  int       mParamCount;

  
  /* Samples */
  /* Linear Axis */
  Sample *mAxisAct[MAX_AXIS];
  Sample *mAxisCom[MAX_AXIS];
  Sample *mAxisLoad[MAX_AXIS];
  Condition *mAxisTravel[MAX_AXIS];
  Condition *mAxisOverheat[MAX_AXIS];
  Condition *mAxisServo[MAX_AXIS];
  int mXPathIndex, mYPathIndex, mZPathIndex;

  /* Spindle */
  Sample *mSpindleSpeed[MAX_SPINDLE];
  Sample *mSpindleLoad[MAX_SPINDLE];
  
  /* Path Feedrate */
  Sample mPathFeedrate;
  PathPosition mPathPosition;
  
  unsigned short mFlibhndl;
  bool mConnected, mConfigured;
  int mDevicePort;
  const char *mDeviceIP;
  int mProgramNum;
  bool mCommentUnknown;    /* 上次读程序注释失败，需要定时重试 */
  DWORD mCommentNextRetry; /* GetTickCount() 下次重试时间 */
  int mConnectTimeoutSec;  /* cnc_allclibhndl3 连接超时（秒） */
  int mReconnectWaitMs;    /* 连接失败后的等待时间（ms） */
  int mCommentRetryMs;     /* UNKNOWN 注释重试间隔（ms） */
  ODBSYS mInfo;
  double mAxisDivisor[MAX_AXIS];

  short mAxisCount, mSpindleCount;
  ConditionList mActiveConditions;

  /* Local program-control channel (127.0.0.1:shdr_port+1000). */
  intptr_t mProgListen;
  std::string mProgBuf;
  bool mProgInit;
  void initProgramControl();
  void closeProgramControl();
  std::string handleProgramCommand(const std::string &line);

protected:
  void connect();
  void configure();
  void configAxesNames();
  void configSpindleNames();
  void configMacrosAndPMC();
  
  void reconnect();
  void disconnect();
  void getPositions();
  void getLine();
  void getStatus();
  void getMessages();
  Condition *translateAlarmNo(long aNum, int aAxis);
  void getCondition(long aAlarm);
  void getAxisLoad();
  void getSpindleLoad();
  void getHeader();
  int  getProgramComment(char *out, int size);

  void getMacros();
  void getPMC();
  void getParams();


public:
  FanucAdapter(int aServerPort, int aScanDelay = 100);
  ~FanucAdapter();

  void setConnectTimeout(int aSec) { mConnectTimeoutSec = aSec; }
  void setReconnectWait(int aMs) { mReconnectWaitMs = aMs; }
  void setCommentRetry(int aMs) { mCommentRetryMs = aMs; }
  
  // For Service
  virtual void initialize(int aArgc, const char *aArgv[]);
  virtual void start();
  virtual void stop();
  
  virtual void pollBackground();
  virtual void gatherDeviceData();
};

#endif
