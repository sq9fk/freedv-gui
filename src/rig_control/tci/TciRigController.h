//=========================================================================
// Name:            TciRigController.h
// Purpose:         Interface for control via TCI (Transceiver Control
//                  Interface, https://github.com/ExpertSDR3/TCI).
//
// Authors:         SQ9FK
// License:
//
//  All rights reserved.
//
//  This program is free software; you can redistribute it and/or modify
//  it under the terms of the GNU General Public License version 2.1,
//  as published by the Free Software Foundation.  This program is
//  distributed in the hope that it will be useful, but WITHOUT ANY
//  WARRANTY; without even the implied warranty of MERCHANTABILITY or
//  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public
//  License for more details.
//
//  You should have received a copy of the GNU General Public License
//  along with this program; if not, see <http://www.gnu.org/licenses/>.
//
//=========================================================================

#ifndef TCI_RIG_CONTROLLER_H
#define TCI_RIG_CONTROLLER_H

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "ThreadedObject.h"
#include "ThreadedTimer.h"
#include "../IRigFrequencyController.h"
#include "../IRigPttController.h"

class TciWebSocket;

// Frequency, mode and PTT control of a radio through a TCI server: an SDR
// program (ExpertSDR, Thetis, AetherSDR, ...) or a server for other radios.
// Audio isn't exchanged over TCI here: it still goes through sound devices.
class TciRigController : public ThreadedObject, public IRigFrequencyController, public IRigPttController
{
public:
    static constexpr int DEFAULT_PORT = 40001;

    // A command as sent over TCI: "name:arg1,arg2,...;".
    struct Command
    {
        std::string name; // lower case
        std::vector<std::string> args;
    };

    // trx is the transceiver to control (0 for the first one).
    TciRigController(std::string host, int port, int trx = 0, bool restoreFreqModeOnDisconnect = false, bool freqOnly = false);
    virtual ~TciRigController();

    virtual void connect() override;
    virtual void disconnect() override;
    virtual bool isConnected() override;
    virtual void ptt(bool state) override;
    virtual void setFrequency(uint64_t frequency) override;
    virtual void setMode(IRigFrequencyController::Mode mode) override;
    virtual void requestCurrentFrequencyMode() override;

    virtual int getRigResponseTimeMicroseconds() override;

    // Takes the complete commands off the front of what's been received,
    // leaving any incomplete one in the buffer.
    static std::vector<Command> ParseCommands(std::string& buffer);

    // The mode a TCI modulation name stands for (UNKNOWN if none).
    static Mode ModeFromTciName(std::string const& name);

    // The TCI modulation name to use for a mode, given the ones the server
    // listed in MODULATIONS_LIST (all of TCI's if that's empty). A data mode
    // falls back to its voice counterpart if the server lacks it.
    static std::string TciNameForMode(Mode mode, std::vector<std::string> const& supported);

private:
    enum class State
    {
        Disconnected,
        Connecting,
        Connected,
    };

    std::string host_;
    int port_;
    int trx_;
    bool restoreOnDisconnect_;
    bool freqOnly_;

    // Everything below is only used on this object's thread, except where
    // noted.
    std::atomic<State> state_;
    std::atomic<uint64_t> session_; // changes with every connection made and dropped
    std::unique_ptr<TciWebSocket> ws_;
    bool wsOpen_;
    std::string rxBuffer_;
    std::vector<std::string> modulations_;

    uint64_t origFreq_;
    std::string origMode_;
    uint64_t currFreq_;
    IRigFrequencyController::Mode currMode_;
    std::string currModeName_;

    // Asked for while not connected; applied once connected.
    uint64_t pendingFreq_;
    IRigFrequencyController::Mode pendingMode_;

    bool pttSet_;        // last PTT state asked for
    bool pttReported_;   // last PTT state passed on through onPttChange
    bool pttAckPending_; // waiting for the server to say it's done
    std::chrono::steady_clock::time_point pttRequestedAt_;
    std::atomic<int> rigResponseTime_;
    std::atomic<bool> destroying_;

    ThreadedTimer connectTimer_;
    ThreadedTimer pttAckTimer_;

    void connectImpl_();
    void disconnectImpl_();
    void pttImpl_(bool state);
    void setFrequencyImpl_(uint64_t frequencyHz);
    void setModeImpl_(IRigFrequencyController::Mode mode);
    void requestCurrentFrequencyModeImpl_();

    void onWsOpen_();
    void onWsClose_();
    void onWsText_(std::string const& text);
    void onConnectTimeout_();
    void onPttAckTimeout_();

    void handleCommand_(Command const& cmd);
    void handlePttReport_(bool state);
    void onReady_();
    void failConnect_(std::string const& error);
    void dropConnection_();
    void reportFreqMode_();
    void send_(std::string const& cmd);
    void notePttAnswered_();
    bool isOurTrx_(Command const& cmd);
};

#endif // TCI_RIG_CONTROLLER_H
