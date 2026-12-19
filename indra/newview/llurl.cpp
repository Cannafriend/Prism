/**
 * @file llurl.cpp
 * @brief Text url class
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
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

#include "llviewerprecompiledheaders.h"
#include "llurl.h"
#include "llerror.h"

#if LL_LINUX
#pragma GCC diagnostic ignored "-Wstringop-truncation"
#endif


LLURL::LLURL()
{
    init("");
}

LLURL::LLURL(const LLURL &url)
{
    if (this != &url)
    {
        init(url.getFQURL());
    }
    else
    {
        init("");
    }
}

LLURL::LLURL(const char * url)
{
    init(url);
}

LLURL::~LLURL()
{
    cleanup();
}

void LLURL::init(const char * url)
{
    mURI[0] = '\0';
    mAuthority[0] = '\0';
    mPath[0] = '\0';
    mFilename[0] = '\0';
    mExtension[0] = '\0';
    mTag[0] = '\0';

    char url_copy[MAX_STRING];      /* Flawfinder: ignore */

    LLStringUtil::copy(url_copy, url, sizeof(url_copy));

    char *parse;
    char *leftover_url = url_copy;
    size_t span = 0;

    // copy and lop off tag
    if ((parse = strchr(url_copy,'#')))
    {
        LLStringUtil::copy(mTag, parse + 1, sizeof(mTag));
        *parse = '\0';
    }

    // copy out URI if it exists, update leftover_url
    if ((parse = strchr(url_copy,':')))
    {
        *parse = '\0';
        LLStringUtil::copy(mURI, leftover_url, sizeof(mURI));
        leftover_url = parse + 1;
    }

    // copy out authority if it exists, update leftover_url
    if ((leftover_url[0] == '/') && (leftover_url[1] == '/'))
    {
        leftover_url += 2; // skip the "//"

        span = strcspn(leftover_url, "/");
        const size_t auth_len = llmin(span, sizeof(mAuthority) - 1);
        memcpy(mAuthority, leftover_url, auth_len);
        mAuthority[auth_len] = '\0';
        leftover_url += span;
    }

    if ((parse = strrchr(leftover_url,'.')))
    {
        // copy and lop off extension
        LLStringUtil::copy(mExtension, parse + 1, sizeof(mExtension));
        *parse = '\0';
    }

    if ((parse = strrchr(leftover_url,'/')))
    {
        parse++;
    }
    else
    {
        parse = leftover_url;
    }

    // copy and lop off filename
    LLStringUtil::copy(mFilename, parse, sizeof(mFilename));
    *parse = '\0';

    // what's left should be the path
    LLStringUtil::copy(mPath, leftover_url, sizeof(mPath));

//  LL_INFOS() << url << "  decomposed into: " << LL_ENDL;
//  LL_INFOS() << "  URI : <" << mURI << ">" << LL_ENDL;
//  LL_INFOS() << "  Auth: <" << mAuthority << ">" << LL_ENDL;
//  LL_INFOS() << "  Path: <" << mPath << ">" << LL_ENDL;
//  LL_INFOS() << "  File: <" << mFilename << ">" << LL_ENDL;
//  LL_INFOS() << "  Ext : <" << mExtension << ">" << LL_ENDL;
//  LL_INFOS() << "  Tag : <" << mTag << ">" << LL_ENDL;
}

void LLURL::cleanup()
{
}

// Copy assignment
LLURL &LLURL::operator=(const LLURL &rhs)
{
    if (this != &rhs)
    {
        this->init(rhs.getFQURL());
    }

    return *this;
}

// Compare
bool LLURL::operator==(const LLURL &rhs) const
{
    if ((strcmp(mURI, rhs.mURI))
        || (strcmp(mAuthority, rhs.mAuthority))
        || (strcmp(mPath, rhs.mPath))
        || (strcmp(mFilename, rhs.mFilename))
        || (strcmp(mExtension, rhs.mExtension))
        || (strcmp(mTag, rhs.mTag))
        )
    {
        return false;
    }
    return true;
}

bool LLURL::operator!=(const LLURL& rhs) const
{
    return !(*this == rhs);
}

const char * LLURL::getFQURL() const
{
    std::string fqurl;
    fqurl.reserve(LL_MAX_PATH);

    if (mURI[0])
    {
        fqurl.append(mURI);
        fqurl.push_back(':');
        if (mAuthority[0])
        {
            fqurl.append("//");
        }
    }

    if (mAuthority[0])
    {
        fqurl.append(mAuthority);
    }

    fqurl.append(mPath);
    fqurl.append(mFilename);

    if (mExtension[0])
    {
        fqurl.push_back('.');
        fqurl.append(mExtension);
    }

    if (mTag[0])
    {
        fqurl.push_back('#');
        fqurl.append(mTag);
    }

    snprintf(LLURL::sReturnString, sizeof(LLURL::sReturnString), "%s", fqurl.c_str());

    return LLURL::sReturnString;
}


const char* LLURL::updateRelativePath(const LLURL &url)
{
    if (mPath[0] != '/')
    {
        // start with existing path
        std::string new_path(url.mPath);
        const std::string rel_path(mPath);

        size_t pos = 0;
        while (pos < rel_path.size())
        {
            size_t slash = rel_path.find('/', pos);
            std::string seg = (slash == std::string::npos)
                ? rel_path.substr(pos)
                : rel_path.substr(pos, slash - pos);
            pos = (slash == std::string::npos) ? rel_path.size() : slash + 1;

            if (seg.empty() || seg == ".")
            {
                // skip empty or current-directory segments
                continue;
            }
            else if (seg == "..")
            {
                size_t last_slash = new_path.rfind('/');
                if (last_slash != std::string::npos)
                {
                    new_path.erase(last_slash);
                    size_t prev_slash = new_path.rfind('/');
                    if (prev_slash != std::string::npos)
                    {
                        new_path.erase(prev_slash + 1);
                    }
                    else
                    {
                        new_path.clear();
                    }
                }
                else
                {
                    new_path.append("../");
                }
            }
            else
            {
                new_path.append(seg);
                new_path.push_back('/');
            }
        }
        snprintf(mPath, sizeof(mPath), "%s", new_path.c_str());
    }
    return mPath;
}

const char * LLURL::getFullPath()
{
    snprintf(LLURL::sReturnString, sizeof(LLURL::sReturnString), "%s%s.%s", mPath, mFilename, mExtension);
    return sReturnString;
}

const char * LLURL::getAuthority()
{
    LLStringUtil::copy(LLURL::sReturnString, mAuthority, sizeof(LLURL::sReturnString));
    return(sReturnString);
}

char LLURL::sReturnString[LL_MAX_PATH] = "";
