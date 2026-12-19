/**
 * @file llformat.cpp
 * @date   January 2007
 * @brief string formatting utility
 *
 * $LicenseInfo:firstyear=2007&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "linden_common.h"

#include "fsyspath.h"
#include "llcrashlock.h"
#include "lldir.h"
#include "llsd.h"
#include "llsdserialize.h"
#include "llframetimer.h"
#include <string>
#include <stdio.h>


#if LL_WINDOWS   //For windows platform.
#include <TlHelp32.h>

bool LLCrashLock::isProcessAlive(U32 pid, const std::string& pname)
{
    std::wstring wpname = ll_convert_string_to_wide(pname);

    HANDLE snapshot;
    PROCESSENTRY32 pe32{};

    bool matched = false;

    snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    else
    {
        pe32.dwSize = sizeof(PROCESSENTRY32);
        if (Process32First(snapshot, &pe32))
        {
            do {
                std::wstring wexecname = pe32.szExeFile;
                std::string execname = ll_convert_wide_to_string(wexecname);
                if (!wpname.compare(pe32.szExeFile))
                {
                    if (pid == (U32)pe32.th32ProcessID)
                    {
                        matched = true;
                        break;
                    }
                }
            } while (Process32Next(snapshot, &pe32));
        }
    }

    CloseHandle(snapshot);
    return matched;
}

#else   //Everyone Else
#include <cerrno>
#include <fstream>
#include <limits>
#include <signal.h>
#include <sstream>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

bool LLCrashLock::isProcessAlive(U32 pid, const std::string& pname)
{
    if (pid == 0 || pname.empty() || static_cast<U64>(pid) > static_cast<U64>(std::numeric_limits<pid_t>::max()))
    {
        return false;
    }

    const pid_t target_pid = static_cast<pid_t>(pid);
    if (target_pid <= 0)
    {
        return false;
    }

    if (kill(target_pid, 0) != 0 && errno != EPERM)
    {
        return false;
    }

#if LL_LINUX
    const std::string proc_base = "/proc/" + std::to_string(pid);

    std::ifstream cmdline_file(proc_base + "/cmdline", std::ios::in | std::ios::binary);
    if (cmdline_file.is_open())
    {
        std::string argv0;
        if (std::getline(cmdline_file, argv0, '\0') && !argv0.empty())
        {
            const std::size_t slash = argv0.find_last_of('/');
            const std::string_view base = (slash != std::string::npos)
                ? std::string_view(argv0).substr(slash + 1)
                : std::string_view(argv0);
            if (base.find(pname) != std::string_view::npos)
            {
                return true;
            }
        }
    }

    std::ifstream comm_file(proc_base + "/comm");
    if (comm_file.is_open())
    {
        std::string comm;
        if (std::getline(comm_file, comm))
        {
            if (!comm.empty() && comm.back() == '\r')
            {
                comm.pop_back();
            }
            if (!comm.empty() && comm.find(pname) != std::string::npos)
            {
                return true;
            }
        }
    }

    return false;
#else
    int pipefd[2];
    if (pipe(pipefd) != 0)
    {
        return false;
    }

    const char* const pattern = pname.c_str();
    const pid_t child = fork();
    if (child < 0)
    {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }

    if (child == 0)
    {
        close(pipefd[0]);
        if (pipefd[1] != STDOUT_FILENO)
        {
            while (dup2(pipefd[1], STDOUT_FILENO) < 0)
            {
                if (errno != EINTR)
                {
                    _exit(127);
                }
            }
            close(pipefd[1]);
        }

        char* const argv[] = {
            const_cast<char*>("pgrep"),
            const_cast<char*>("--"),
            const_cast<char*>(pattern),
            nullptr
        };
        execvp("pgrep", argv);
        _exit(127);
    }

    close(pipefd[1]);

    std::string output;
    char buf[256];
    bool read_error = false;
    for (;;)
    {
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0)
        {
            output.append(buf, static_cast<size_t>(n));
        }
        else if (n == 0)
        {
            break;
        }
        else if (errno == EINTR)
        {
            continue;
        }
        else
        {
            read_error = true;
            break;
        }
    }
    close(pipefd[0]);

    int status = 0;
    pid_t wret = -1;
    do
    {
        wret = waitpid(child, &status, 0);
    } while (wret < 0 && errno == EINTR);

    if (read_error || wret < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        return false;
    }

    const std::string target_pid_str = std::to_string(pid);
    std::istringstream iss(output);
    std::string line;
    while (std::getline(iss, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line == target_pid_str)
        {
            return true;
        }
    }

    return false;
#endif
}
#endif //Everyone else.


LLCrashLock::LLCrashLock() : mCleanUp(true), mWaitingPID(0)
{
}

void LLCrashLock::setCleanUp(bool cleanup)
{
    mCleanUp = cleanup;  //Allow cleanup to be disabled for debugging.
}

LLSD LLCrashLock::getLockFile(std::string filename)
{
    LLSD lock_sd = LLSD::emptyMap();

    llifstream ifile(filename.c_str());

    if (ifile.is_open())
    {
        LLSDSerialize::fromXML(lock_sd, ifile);
        ifile.close();
    }

    return lock_sd;
}

bool LLCrashLock::putLockFile(std::string filename, const LLSD& data)
{
    bool result = true;
    llofstream ofile(filename.c_str());

    if (!LLSDSerialize::toXML(data,ofile))
    {
        result=false;
    }
    ofile.close();
    return result;
}

bool LLCrashLock::requestMaster( F32 timeout )
{
    if (mMaster.empty())
    {
            mMaster = gDirUtilp->getExpandedFilename(LL_PATH_LOGS,
                                            "crash_master.lock");
    }

    LLSD lock_sd=getLockFile(mMaster);

    if (lock_sd.has("pid"))
    {
        mWaitingPID = lock_sd["pid"].asInteger();
        if ( isProcessAlive(mWaitingPID, gDirUtilp->getExecutableFilename()) )
        {
            mTimer.resetWithExpiry(timeout);
            return false;
        }
    }

    U32 pid = getpid();
    lock_sd["pid"] = (LLSD::Integer)pid;
    return putLockFile(mMaster,lock_sd);
}

bool LLCrashLock::checkMaster()
{
    if (mWaitingPID)
    {
        return (!isProcessAlive(mWaitingPID, gDirUtilp->getExecutableFilename()));
    }
    return  false;
}

bool LLCrashLock::isWaiting()
{
    return !mTimer.hasExpired();
}

void LLCrashLock::releaseMaster()
{
    //Yeeeeeeehaw
    unlink(mMaster.c_str());
}

LLSD LLCrashLock::getProcessList()
{
    if (mDumpTable.empty())
    {
        mDumpTable= gDirUtilp->getExpandedFilename(LL_PATH_LOGS,
                                                "crash_table.lock");
    }
   return getLockFile(mDumpTable);
}

//static
bool LLCrashLock::fileExists(std::string filename)
{
    return std::filesystem::exists(fsyspath(filename));
}

void LLCrashLock::cleanupProcess(std::string proc_dir)
{
    std::filesystem::remove_all(fsyspath(proc_dir));
}

bool LLCrashLock::putProcessList(const LLSD& proc_sd)
{
    return putLockFile(mDumpTable,proc_sd);
}
