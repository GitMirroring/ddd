// $Id$ -*- C++ -*-
// Determine file type

// Copyright (C) 1995 Technische Universitaet Braunschweig, Germany.
// Copyright (C) 2000 Universitaet Passau, Germany.
// Copyright (C) 2001, 2003, 2005 Free Software Foundation, Inc.
// Written by Andreas Zeller <zeller@gnu.org>.
// 
// This file is part of DDD.
// 
// DDD is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public
// License as published by the Free Software Foundation; either
// version 3 of the License, or (at your option) any later version.
// 
// DDD is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See the GNU General Public License for more details.
// 
// You should have received a copy of the GNU General Public
// License along with DDD -- see the file COPYING.
// If not, see <http://www.gnu.org/licenses/>.
// 
// DDD is the data display debugger.
// For details, see the DDD World-Wide-Web page, 
// `http://www.gnu.org/software/ddd/',
// or send a mail to the DDD developers <ddd@gnu.org>.

char filetype_rcsid[] = 
    "$Id$";

#include "filetype.h"

#include "config.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

extern "C" {
#include <sys/types.h>
#include <unistd.h>
#include <ctype.h>

#if HAVE_SYS_STAT_H
#include <sys/stat.h>
#endif

#include <fcntl.h>
}

#if HAVE_ELF_H
#include <elf.h>
#endif

#include <vector>

#include "regexps.h"

// Test for regular file - see stat(3)
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif

// Test for directory - see stat(3)
#ifndef S_ISDIR
#define	S_ISDIR(m) (((m) & _IFMT) == _IFDIR)
#endif

#if !HAVE_POPEN_DECL
extern "C" FILE *popen(const char *command, const char *mode);
#endif
#if !HAVE_PCLOSE_DECL
extern "C" int pclose(FILE *stream);
#endif


//-----------------------------------------------------------------------------
// Determine file types
//-----------------------------------------------------------------------------

// True if FILE_NAME is a regular file
bool is_regular_file(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    return S_ISREG(sb.st_mode);
}

// True if FILE_NAME contains non-TEXT characters
bool is_binary_file(const string& file_name)
{
    char buf[16];

    int fd = open(file_name.chars(), O_RDONLY);
    if (fd < 0)
	return false;
    int n = read(fd, buf, sizeof(buf));
    close(fd);

    for (int i = 0; i < n; i++)
    {
	char c = buf[i];
	if (iscntrl(c) && c != '\t' && c != '\n' && c != '\r' && c != '\b'
	    && c != '\v')
	    return true;
    }

    return false;
}

// True if FILE_NAME is an executable file
bool is_cmd_file(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    if (!S_ISREG(sb.st_mode))
	return false;		// not a regular file

    if (!(sb.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
	return false;		// not executable

    return true;
}

// True if FILE_NAME is an executable binary file
bool is_exec_file(const string& file_name)
{
    return is_cmd_file(file_name) && is_binary_file(file_name);
}

// True if FILE_NAME is an executable binary debuggee
bool is_debuggee_file(const string& file_name)
{
    return is_exec_file(file_name);
}


//-----------------------------------------------------------------------------
// ELF properties
//-----------------------------------------------------------------------------

#if HAVE_ELF_H

// Read SIZE bytes at OFFSET of FD into BUF.  Return true on success.
static bool read_at(int fd, void *buf, size_t size, uint64_t offset)
{
    return pread(fd, buf, size, off_t(offset)) == ssize_t(size);
}

// Read the contents of section SH, followed by a '\0'.
// Return just the '\0' if SH cannot be read.
template <class Shdr>
static std::vector<char> read_section(int fd, const Shdr& sh)
{
    // String tables and dynamic sections are small; anything
    // larger is most likely a broken file.
    const uint64_t max_size = 16 * 1024 * 1024;

    std::vector<char> data;
    if (sh.sh_type != SHT_NOBITS && sh.sh_size <= max_size)
    {
        data.resize(sh.sh_size);
        if (!read_at(fd, data.data(), data.size(), sh.sh_offset))
            data.clear();
    }
    data.push_back('\0');
    return data;
}

// True if NAME is a section holding NVIDIA or AMD device code
static bool is_cuda_section(const char *name)
{
    return strcmp(name, ".nv_fatbin") == 0
        || strcmp(name, ".nvFatBinSegment") == 0
        || strcmp(name, "__nv_relfatbin") == 0;
}

static bool is_hip_section(const char *name)
{
    return strcmp(name, ".hip_fatbin") == 0
        || strcmp(name, ".hipFatBinSegment") == 0;
}

// True if NAME starts with PREFIX
static bool has_prefix(const char *name, const char *prefix)
{
    return strncmp(name, prefix, strlen(prefix)) == 0;
}

// Scan the section headers of the ELF file FD (in host byte order)
// for GPU code and for GPU runtime libraries it needs.
template <class Ehdr, class Shdr, class Dyn>
static void scan_elf_sections(int fd, ElfInfo& info)
{
    Ehdr ehdr;
    if (!read_at(fd, &ehdr, sizeof ehdr, 0))
        return;

    if (ehdr.e_shoff == 0 || ehdr.e_shentsize != sizeof(Shdr))
        return;

    // With many sections, the real counts are kept in section 0
    Shdr sh0;
    if (!read_at(fd, &sh0, sizeof sh0, ehdr.e_shoff))
        return;
    uint64_t shnum    = ehdr.e_shnum != 0 ? ehdr.e_shnum : sh0.sh_size;
    uint64_t shstrndx = ehdr.e_shstrndx != SHN_XINDEX ? ehdr.e_shstrndx : sh0.sh_link;
    if (shnum == 0 || shnum > 1000000 || shstrndx >= shnum)
        return;

    std::vector<Shdr> shdrs(shnum);
    if (!read_at(fd, shdrs.data(), shnum * sizeof(Shdr), ehdr.e_shoff))
        return;

    const std::vector<char> names = read_section(fd, shdrs[shstrndx]);
    for (const Shdr& sh : shdrs)
    {
        if (sh.sh_name < names.size())
        {
            const char *name = names.data() + sh.sh_name;
            if (is_cuda_section(name))
                info.has_cuda = true;
            if (is_hip_section(name))
                info.has_hip = true;
        }

        if (sh.sh_type != SHT_DYNAMIC || sh.sh_link >= shnum)
            continue;

        // Check the libraries this file needs
        const std::vector<char> dyn  = read_section(fd, sh);
        const std::vector<char> strs = read_section(fd, shdrs[sh.sh_link]);
        const size_t n = (dyn.size() - 1) / sizeof(Dyn);
        for (size_t i = 0; i < n; i++)
        {
            Dyn d;
            memcpy(&d, dyn.data() + i * sizeof(Dyn), sizeof(Dyn));
            if (d.d_tag == DT_NULL)
                break;

            if (d.d_tag != DT_NEEDED || d.d_un.d_val >= strs.size())
                continue;

            const char *lib = strs.data() + d.d_un.d_val;
            if (has_prefix(lib, "libcudart.so") || has_prefix(lib, "libcuda.so"))
                info.has_cuda = true;
            if (has_prefix(lib, "libamdhip64.so"))
                info.has_hip = true;
        }
    }
}

// Read the ELF identification and machine of FILE_NAME
static bool read_elf_machine(const char *file_name, unsigned char ident[EI_NIDENT], int& machine)
{
    int fd = open(file_name, O_RDONLY);
    if (fd < 0)
        return false;

    // e_ident is followed by e_type and e_machine, 2 bytes each
    unsigned char buf[EI_NIDENT + 4];
    bool ok = read_at(fd, buf, sizeof buf, 0) && memcmp(buf, ELFMAG, SELFMAG) == 0;
    close(fd);
    if (!ok)
        return false;

    memcpy(ident, buf, EI_NIDENT);
    const unsigned char *m = buf + EI_NIDENT + 2;
    if (ident[EI_DATA] == ELFDATA2MSB)
        machine = (m[0] << 8) | m[1];
    else
        machine = m[0] | (m[1] << 8);
    return true;
}

// Return the machine DDD runs on, or EM_NONE if unknown
static int host_machine()
{
    static int machine = -1;
    if (machine < 0)
    {
        unsigned char ident[EI_NIDENT];
        if (!read_elf_machine("/proc/self/exe", ident, machine))
            machine = EM_NONE;
    }
    return machine;
}

// Map MACHINE to the 64-bit machine that also runs its programs
static int machine_family(int machine)
{
    switch (machine)
    {
        case EM_386:
            return EM_X86_64;
        case EM_ARM:
            return EM_AARCH64;
        case EM_PPC:
            return EM_PPC64;
        case EM_SPARC:
        case EM_SPARC32PLUS:
            return EM_SPARCV9;
        default:
            return machine;
    }
}

bool get_elf_info(const string& file_name, ElfInfo& info)
{
    info = ElfInfo();

    unsigned char ident[EI_NIDENT];
    int machine;
    if (!read_elf_machine(file_name.chars(), ident, machine))
        return false;

    const int host = host_machine();
    info.foreign_arch = host != EM_NONE && machine != EM_NONE
        && machine_family(machine) != machine_family(host);

    // GPU code only comes with programs for the host, so we only
    // need to read headers in host byte order.
    const unsigned short one = 1;
    const bool host_msb = *(const unsigned char *)&one == 0;
    const bool file_msb = ident[EI_DATA] == ELFDATA2MSB;
    if (info.foreign_arch || host_msb != file_msb)
        return true;

    int fd = open(file_name.chars(), O_RDONLY);
    if (fd < 0)
        return true;

    if (ident[EI_CLASS] == ELFCLASS64)
        scan_elf_sections<Elf64_Ehdr, Elf64_Shdr, Elf64_Dyn>(fd, info);
    else if (ident[EI_CLASS] == ELFCLASS32)
        scan_elf_sections<Elf32_Ehdr, Elf32_Shdr, Elf32_Dyn>(fd, info);

    close(fd);
    return true;
}

#else // !HAVE_ELF_H

bool get_elf_info(const string&, ElfInfo& info)
{
    info = ElfInfo();
    return false;
}

#endif // !HAVE_ELF_H

// True if FILE_NAME is a core file
bool is_core_file(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    if (!S_ISREG(sb.st_mode))
	return false;		// not a regular file

    // Let's try some heuristics to exclude other files...
    if (file_name.contains("core", -1))
	return true;		// looks like a core file

    // Paul E. Raines states: My source files are on an NFS mounted
    // VMS partition that in translation all files are marked
    // executable (like mounting DOS under Linux).
    if (sb.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))
	return false;		// executable

    if (!is_binary_file(file_name))
	return false;		// no binary character in header

    if (file_name.contains(".o", -1))
	return false;		// looks like an object file

    if (file_name.contains(".a", -1))
	return false;		// looks like an archive file

    // FILE_NAME is a core file iff `file FILE_NAME' issues `core'.
    const string cmd = "file " + file_name;
    FILE *fp = popen(cmd.chars(), "r");
    if (fp != 0)
    {
	char line[PATH_MAX];
	(void)! fgets(line, sizeof(line), fp);
	pclose(fp);

	string out(line);
#if RUNTIME_REGEX
	static regex rxcore(".*:.*core.*");
#endif
	return out.matches(rxcore);
    }

    return true;		// `file' not found
}

// True if FILE_NAME is a source file
bool is_source_file(const string& file_name)
{
    if (file_name.contains(".o", -1))
	return false;		// looks like an object file

    if (file_name.contains(".a", -1))
	return false;		// looks like an archive file

    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    if (!S_ISREG(sb.st_mode))
	return false;		// not a regular file

    if (is_binary_file(file_name))
	return false;		// binary character in header

#if 0
    // Paul E. Raines states: My source files are on an NFS mounted
    // VMS partition that in translation all files are marked
    // executable (like mounting DOS under Linux)
    // Hence, this check would filter out all source files.
    // Also note that Python and Perl have executable source files.

    if (sb.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))
	return false;		// executable
#endif

    return true;
}

// True if FILE_NAME is a postscript file
bool is_postscript_file(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    if (!S_ISREG(sb.st_mode))
	return false;		// not a regular file

    char buf[2];

    int fd = open(file_name.chars(), O_RDONLY);
    if (fd < 0)
	return false;
    int n = read(fd, buf, sizeof(buf));
    close(fd);

    return n == 2 
	&& buf[0] == '%'
	&& buf[1] == '!';
}

// True if FILE_NAME is a FIG file
bool is_fig_file(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;		// cannot stat

    if (!S_ISREG(sb.st_mode))
	return false;		// not a regular file

    char buf[4];

    int fd = open(file_name.chars(), O_RDONLY);
    if (fd < 0)
	return false;
    int n = read(fd, buf, sizeof(buf));
    close(fd);

    return n == 4 
	&& buf[0] == '#' 
	&& buf[1] == 'F' 
	&& buf[2] == 'I' 
	&& buf[3] == 'G';
}

// True if FILE_NAME is executable and its first line contains `#! PATTERN'.
static bool has_hashbang(const string& file_name, const string& pattern)
{
    if (!is_cmd_file(file_name))
	return false;

    char buf[BUFSIZ];

    int fd = open(file_name.chars(), O_RDONLY);
    if (fd < 0)
	return false;
    int n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 2)
	return false;

    if (buf[0] != '#' || buf[1] != '!')
	return false;

    string line(buf, n);
    line = line.before('\n');

    return line.contains(pattern);
}

// A Perl file is a standard source file which ends in '.pl' or `.pm'
bool is_perl_file(const string& file_name)
{
    if (!is_source_file(file_name))
	return false;

    if (file_name.contains(".pl", -1) || 
	file_name.contains(".pm", -1) || 
	file_name.contains(".perl", -1) || 
	has_hashbang(file_name, "perl"))
	return true;

    return false;
}

// A Bash file is a standard source file which ends in '.sh' or 
// has #! bash. But we'll also take #! sh as well.
bool is_bash_file(const string& file_name)
{
    if (!is_source_file(file_name))
	return false;

    if (file_name.contains(".sh", -1) 
	|| has_hashbang(file_name, "bash")
	|| has_hashbang(file_name, "sh"))
	return true;

    return false;
}

// A GNU Makefile is a standard source file that usually has the name
// Makefile, GNUmakefilestarts that way or ends `.mk' or `.mak'
bool is_make_file(const string& file_name)
{
    if (!is_source_file(file_name))
	return false;

    if (file_name.contains(".mak", -1) 
	|| file_name.contains(".mk", -1)
	|| file_name.contains("GNUMakefile", -1)
	|| file_name.contains("Makefile", -1)
        || file_name.contains("makefile", -1))
	return true;

    return false;
}

// True if FILE_NAME is a directory
bool is_directory(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return false;

    if (!S_ISDIR(sb.st_mode))
	return false;		// not a directory

    return true;
}

// Return full file name of COMMAND
string cmd_file(const string& command)
{
    const char *path_s = getenv("PATH");
    if (path_s == 0 || command.contains('/'))
	return command;

    // Check if COMMAND occurs in any of the components of PATH
    char buf[2048];
    strncpy(buf, path_s, sizeof(buf) - 1);
    for (const char *dir = strtok(buf, ":"); dir != 0; dir = strtok(0, ":"))
    {
	string path = string(dir) + '/' + command;
	if (is_cmd_file(path))
	    return path;
    }

    return command;
}

// Return last modification time of FILE_NAME
time_t last_modification_time(const string& file_name)
{
    struct stat sb;
    if (stat(file_name.chars(), &sb))
	return 0;

    return sb.st_mtime;
}
