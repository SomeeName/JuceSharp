# Makes JUCE's ASIO scan look a driver up directly.
#
# JUCE checks a driver's class id by walking every class id Windows knows until
# it meets the one it wants: about 11,000 registry calls per scan on a normal PC,
# on the thread that opens the audio device. The id is the key's name, so
# Windows can open it at once. Same key, same value, same answer.
#
# Usage: cmake -DJUCE_SOURCE=<juce checkout> -P patch_juce_asio_scan.cmake
# Running it twice changes nothing. It fails when JUCE's code no longer looks as
# expected: compare the new code with the replacement below, or drop the patch.

set(_file "${JUCE_SOURCE}/modules/juce_audio_devices/native/juce_ASIO_windows.cpp")
file(READ "${_file}" _code)
if(_code MATCHES "JuceSharp: opened directly")
    return()
endif()

set(_begin "    static bool checkClassIsOk (const String& classId)\n    {\n")
set(_end   "        return ok;\n    }\n")
string(FIND "${_code}" "${_begin}" _at)
if(_at EQUAL -1)
    message(FATAL_ERROR "JuceSharp: checkClassIsOk not found in ${_file}")
endif()
string(SUBSTRING "${_code}" 0 ${_at} _before)
string(SUBSTRING "${_code}" ${_at} -1 _rest)
string(FIND "${_rest}" "${_end}" _length)
string(LENGTH "${_end}" _endLength)
math(EXPR _length "${_length} + ${_endLength}")
string(SUBSTRING "${_rest}" 0 ${_length} _old)
string(SUBSTRING "${_rest}" ${_length} -1 _after)
if(NOT _old MATCHES "RegEnumKey \\(hk, index\\+\\+" OR NOT _old MATCHES "InprocServer32")
    message(FATAL_ERROR "JuceSharp: checkClassIsOk in ${_file} is not the code this patch replaces")
endif()

set(_new [==[
    static bool checkClassIsOk (const String& classId)
    {
        // JuceSharp: opened directly instead of walking all of HKEY_CLASSES_ROOT\clsid.
        const auto keyName = "clsid\\" + classId + "\\InprocServer32";
        HKEY pathKey = nullptr;
        bool ok = false;

        if (RegOpenKeyEx (HKEY_CLASSES_ROOT, keyName.toWideCharPointer(), 0, KEY_READ, &pathKey) == ERROR_SUCCESS)
        {
            TCHAR pathName[1024] = {};
            DWORD dtype = REG_SZ;
            DWORD dsize = sizeof (pathName);

            if (RegQueryValueEx (pathKey, nullptr, nullptr, &dtype, (LPBYTE) pathName, &dsize) == ERROR_SUCCESS)
                // In older code, this used to check for the existence of the file, but there are situations
                // where our process doesn't have access to it, but where the driver still loads ok.
                ok = (pathName[0] != 0);

            RegCloseKey (pathKey);
        }

        return ok;
    }
]==])
file(WRITE "${_file}" "${_before}${_new}${_after}")
message(STATUS "JuceSharp: patched the ASIO driver lookup in ${_file}")
