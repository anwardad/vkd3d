/*
 * Copyright 2012 Henri Verbeet
 * Copyright 2019-2025 Elizabeth Figura
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdbool.h>

#define COBJMACROS
#include <d3dcompiler.h>
#include <d3dx9shader.h>

static HRESULT (WINAPI *p_D3DAssemble)(const void *data, SIZE_T datasize, const char *filename,
        const D3D_SHADER_MACRO *defines, ID3DInclude *include, UINT flags, ID3DBlob **shader,
        ID3DBlob **error_messages);
static HRESULT (WINAPI *p_D3DStripShader)(const void *data, SIZE_T data_size, UINT flags, ID3DBlob **blob);
static HRESULT (WINAPI *p_D3DXAssembleShader)(const char *data, UINT data_len, const D3DXMACRO *defines,
        ID3DXInclude *include, DWORD flags, ID3DXBuffer **shader, ID3DXBuffer **error_messages);
static HRESULT (WINAPI *p_D3DXCompileShader)(const char *data, UINT data_len, const D3DXMACRO *defines,
        ID3DXInclude *include, const char *function_name, const char *profile, DWORD flags,
        ID3DXBuffer **shader, ID3DXBuffer **error_messages, ID3DXConstantTable **constant_table);
static HRESULT WINAPI (*p_D3DXCreateEffectCompiler)(const char *data, UINT data_len, const D3DXMACRO *defines,
        ID3DXInclude *include, DWORD flags, ID3DXEffectCompiler **compiler, ID3DXBuffer **error_messages);
static HRESULT (WINAPI *p_D3DXDisassembleShader)(const DWORD *src_data,
        BOOL enable_color, const char *comments, ID3DXBuffer **out);
static HRESULT (WINAPI *p_D3DXPreprocessShader)(const char *data, UINT data_len, const D3DXMACRO *defines,
        ID3DXInclude *include, ID3DXBuffer **shader, ID3DXBuffer **error_messages);

static HMODULE dll;
static pD3DCompile p_D3DCompile;
static pD3DDisassemble p_D3DDisassemble;
static pD3DPreprocess p_D3DPreprocess;

#ifndef D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES
#define D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES (1 << 20)
#endif

enum wined3dc_op
{
    WINED3DC_OP_UNKNOWN,
    WINED3DC_OP_ASSEMBLE,
    WINED3DC_OP_COMPILE,
    WINED3DC_OP_DISASSEMBLE,
    WINED3DC_OP_COMPILE_TO_ASSEMBLY,
    WINED3DC_OP_PREPROCESS,
};

int main(int argc, char *argv[])
{
    enum wined3dc_op operation = WINED3DC_OP_UNKNOWN;
    const char *dll_name = "d3dcompiler_47";
    ID3DXBuffer *d3dx_blob, *d3dx_errors;
    ID3D10Blob *blob, *blob2, *errors;
    const char *entry_point = "main";
    const char *output_name = NULL;
    const char *input_name = NULL;
    const char *profile = NULL;
    BOOL strip = FALSE;
    bool debug = false;
    SIZE_T data_size;
    struct stat st;
    UINT flags = 0;
    char *endptr;
    int fd, res;
    void *data;
    HRESULT hr;
    int optc;

    while ((optc = getopt(argc, argv, "a:bc:d:D:E:e:gio:p:O:sS:uW")) != -1)
    {
        switch (optc)
        {
            case 'a':
                if (operation != WINED3DC_OP_UNKNOWN)
                {
                    fprintf(stderr, "Multiple operations specified.\n");
                    return EXIT_FAILURE;
                }
                operation = WINED3DC_OP_ASSEMBLE;
                input_name = optarg;
                break;

            case 'b':
                flags |= D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY;
                break;

            case 'c':
                if (operation != WINED3DC_OP_UNKNOWN)
                {
                    fprintf(stderr, "Multiple operations specified.\n");
                    return EXIT_FAILURE;
                }
                operation = WINED3DC_OP_COMPILE;
                input_name = optarg;
                break;

            case 'd':
                if (operation != WINED3DC_OP_UNKNOWN)
                {
                    fprintf(stderr, "Multiple operations specified.\n");
                    return EXIT_FAILURE;
                }
                operation = WINED3DC_OP_DISASSEMBLE;
                input_name = optarg;
                break;

            case 'D':
                dll_name = optarg;
                break;

            case 'E':
                if (operation != WINED3DC_OP_UNKNOWN)
                {
                    fprintf(stderr, "Multiple operations specified.\n");
                    return EXIT_FAILURE;
                }
                operation = WINED3DC_OP_PREPROCESS;
                input_name = optarg;
                break;

            case 'e':
                entry_point = optarg;
                break;

            case 'i':
                flags |= D3DCOMPILE_IEEE_STRICTNESS;
                break;

            case 'g':
                debug = true;
                break;

            case 'o':
                output_name = optarg;
                break;

            case 'p':
                profile = optarg;
                break;

            case 'O':
            {
                unsigned int i = strtol(optarg, &endptr, 10);

                if (*endptr || i > 4)
                {
                    fprintf(stderr, "Invalid optimization level %s.\n", optarg);
                    return EXIT_FAILURE;
                }
                switch (i)
                {
                case 0: flags |= D3DCOMPILE_SKIP_OPTIMIZATION; break;
                case 1: flags |= D3DCOMPILE_OPTIMIZATION_LEVEL0; break;
                case 2: break;
                case 3: flags |= D3DCOMPILE_OPTIMIZATION_LEVEL2; break;
                case 4: flags |= D3DCOMPILE_OPTIMIZATION_LEVEL3; break;
                }

                break;
            }

            case 's':
                strip = TRUE;
                break;

            case 'S':
                if (operation != WINED3DC_OP_UNKNOWN)
                {
                    fprintf(stderr, "Multiple operations specified.\n");
                    return EXIT_FAILURE;
                }
                operation = WINED3DC_OP_COMPILE_TO_ASSEMBLY;
                input_name = optarg;
                break;

            case 'u':
                flags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
                break;

            case 'W':
                flags |= D3DCOMPILE_SKIP_VALIDATION;
                break;

            default:
                fprintf(stderr, "Unknown option.\n");
                return EXIT_FAILURE;
        }
    }

    if (!(dll = LoadLibraryA(dll_name)))
    {
        fprintf(stderr, "Failed to load %s, error %u.\n", dll_name, GetLastError());
        return EXIT_FAILURE;
    }

    if (!strncasecmp(dll_name, "d3dcompiler_", 12))
    {
        unsigned int dll_version = strtoul(dll_name + 12, &endptr, 10);

        if (dll_version < 41 && operation == WINED3DC_OP_ASSEMBLE)
        {
            fprintf(stderr, "Cannot assemble with d3dcompiler versions earlier than 41.\n");
            return EXIT_FAILURE;
        }

        if (dll_version < 40 && strip)
            fprintf(stderr, "Cannot strip with d3dcompiler versions earlier than 40; ignoring.\n");

        if (dll_version < 40)
        {
            p_D3DCompile = (void *)GetProcAddress(dll, "D3DCompileFromMemory");
            p_D3DDisassemble = (void *)GetProcAddress(dll, "D3DDisassembleCode");
            p_D3DPreprocess = (void *)GetProcAddress(dll, "D3DPreprocessFromMemory");
        }
        else
        {
            p_D3DAssemble = (void *)GetProcAddress(dll, "D3DAssemble");
            p_D3DCompile = (void *)GetProcAddress(dll, "D3DCompile");
            p_D3DDisassemble = (void *)GetProcAddress(dll, "D3DDisassemble");
            p_D3DPreprocess = (void *)GetProcAddress(dll, "D3DPreprocess");
            p_D3DStripShader = (void *)GetProcAddress(dll, "D3DStripShader");
        }
    }
    else if (!strncasecmp(dll_name, "d3dx9_", 6))
    {
        p_D3DXAssembleShader = (void *)GetProcAddress(dll, "D3DXAssembleShader");
        p_D3DXCompileShader = (void *)GetProcAddress(dll, "D3DXCompileShader");
        p_D3DXCreateEffectCompiler = (void *)GetProcAddress(dll, "D3DXCreateEffectCompiler");
        p_D3DXDisassembleShader = (void *)GetProcAddress(dll, "D3DXDisassembleShader");
        p_D3DXPreprocessShader = (void *)GetProcAddress(dll, "D3DXPreprocessShader");
    }
    else
    {
        fprintf(stderr, "Unrecognized DLL name %s.\n", dll_name);
        return EXIT_FAILURE;
    }

    if (operation == WINED3DC_OP_UNKNOWN)
    {
        fprintf(stderr, "No operation specified.\n");
        return EXIT_FAILURE;
    }

    if (operation == WINED3DC_OP_COMPILE && !profile)
    {
        fprintf(stderr, "No profile specified.\n");
        return EXIT_FAILURE;
    }

    if (!output_name)
    {
        fprintf(stderr, "No output file specified.\n");
        return EXIT_FAILURE;
    }

    if ((fd = open(input_name, O_RDONLY | O_BINARY)) == -1)
    {
        fprintf(stderr, "Failed to open %s.\n", input_name);
        return EXIT_FAILURE;
    }

    if (fstat(fd, &st) == -1)
    {
        fprintf(stderr, "Failed to stat fd.\n");
        return EXIT_FAILURE;
    }

    data_size = st.st_size;
    if (!(data = malloc(data_size)))
    {
        fprintf(stderr, "Failed to allocate memory.\n");
        return EXIT_FAILURE;
    }

    if ((res = read(fd, data, data_size)) != data_size)
    {
        fprintf(stderr, "Failed to read file.\n");
        return EXIT_FAILURE;
    }

    close(fd);

    switch (operation)
    {
        case WINED3DC_OP_ASSEMBLE:
            if (p_D3DAssemble)
            {
                hr = p_D3DAssemble(data, data_size, input_name, NULL, NULL, flags, &blob, &errors);
                if (errors)
                    fprintf(stderr, "%s\n", (char *)ID3D10Blob_GetBufferPointer(errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to assemble shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3D10Blob_GetBufferPointer(blob);
                data_size = ID3D10Blob_GetBufferSize(blob);
            }
            else
            {
                hr = p_D3DXAssembleShader(data, data_size, NULL, NULL, flags, &d3dx_blob, &d3dx_errors);
                if (d3dx_errors)
                    fprintf(stderr, "%s\n", (char *)ID3DXBuffer_GetBufferPointer(d3dx_errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to assemble shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3DXBuffer_GetBufferPointer(d3dx_blob);
                data_size = ID3DXBuffer_GetBufferSize(d3dx_blob);
            }
            break;

        case WINED3DC_OP_COMPILE:
        case WINED3DC_OP_COMPILE_TO_ASSEMBLY:

            flags |= D3DCOMPILE_PREFER_FLOW_CONTROL;

            if (debug)
                flags |= D3DCOMPILE_DEBUG;

            if (!strncmp(profile, "lib_", strlen("lib_")))
                entry_point = NULL;

            if (p_D3DCompile)
            {
                hr = p_D3DCompile(data, data_size, input_name, NULL, NULL,
                        entry_point, profile, flags, 0, &blob, &errors);
                if (errors)
                    fprintf(stderr, "%s\n", (char *)ID3D10Blob_GetBufferPointer(errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to compile shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3D10Blob_GetBufferPointer(blob);
                data_size = ID3D10Blob_GetBufferSize(blob);
            }
            else if (!strncmp(profile, "fx_", strlen("fx_")))
            {
                ID3DXEffectCompiler *compiler;

                hr = p_D3DXCreateEffectCompiler(data, data_size, NULL, NULL, flags, &compiler, &d3dx_errors);
                if (d3dx_errors)
                {
                    fprintf(stderr, "%s\n", (char *)ID3DXBuffer_GetBufferPointer(d3dx_errors));
                    ID3DXBuffer_Release(d3dx_errors);
                }
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to create effect compiler, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }

                hr = compiler->lpVtbl->CompileEffect(compiler, flags, &d3dx_blob, &d3dx_errors);
                if (d3dx_errors)
                    fprintf(stderr, "%s\n", (char *)ID3DXBuffer_GetBufferPointer(d3dx_errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to compile effect, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3DXBuffer_GetBufferPointer(d3dx_blob);
                data_size = ID3DXBuffer_GetBufferSize(d3dx_blob);
            }
            else
            {
                hr = p_D3DXCompileShader(data, data_size, NULL, NULL, entry_point,
                        profile, flags, &d3dx_blob, &d3dx_errors, NULL);
                if (d3dx_errors)
                    fprintf(stderr, "%s\n", (char *)ID3DXBuffer_GetBufferPointer(d3dx_errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to compile shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3DXBuffer_GetBufferPointer(d3dx_blob);
                data_size = ID3DXBuffer_GetBufferSize(d3dx_blob);
            }

            if (strip && p_D3DStripShader)
            {
                if (FAILED(hr = p_D3DStripShader(data, data_size, D3DCOMPILER_STRIP_DEBUG_INFO
                        | D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_TEST_BLOBS, &blob2)))
                {
                    fprintf(stderr, "Failed to strip shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3D10Blob_GetBufferPointer(blob2);
                data_size = ID3D10Blob_GetBufferSize(blob2);
            }

            if (operation == WINED3DC_OP_COMPILE)
                break;

            /* fall through */
        case WINED3DC_OP_DISASSEMBLE:
            if (p_D3DDisassemble)
            {
                if (FAILED(hr = p_D3DDisassemble(data, data_size, 0, "", &blob)))
                {
                    fprintf(stderr, "Failed to disassemble shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3D10Blob_GetBufferPointer(blob);
                data_size = ID3D10Blob_GetBufferSize(blob);
            }
            else
            {
                if (FAILED(hr = p_D3DXDisassembleShader(data, FALSE, "", &d3dx_blob)))
                {
                    fprintf(stderr, "Failed to disassemble shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3DXBuffer_GetBufferPointer(d3dx_blob);
                data_size = ID3DXBuffer_GetBufferSize(d3dx_blob);
            }
            break;

        case WINED3DC_OP_PREPROCESS:
            if (p_D3DPreprocess)
            {
                hr = p_D3DPreprocess(data, data_size, input_name, NULL, D3D_COMPILE_STANDARD_FILE_INCLUDE, &blob, &errors);
                if (errors)
                    fprintf(stderr, "%s\n", (char *)ID3D10Blob_GetBufferPointer(errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to preprocess shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3D10Blob_GetBufferPointer(blob);
                data_size = ID3D10Blob_GetBufferSize(blob);
            }
            else
            {
                hr = p_D3DXPreprocessShader(data, data_size, NULL, NULL, &d3dx_blob, &d3dx_errors);
                if (d3dx_errors)
                    fprintf(stderr, "%s\n", (char *)ID3DXBuffer_GetBufferPointer(d3dx_errors));
                if (FAILED(hr))
                {
                    fprintf(stderr, "Failed to preprocess shader, hr %#x.\n", hr);
                    return EXIT_FAILURE;
                }
                data = ID3DXBuffer_GetBufferPointer(d3dx_blob);
                data_size = ID3DXBuffer_GetBufferSize(d3dx_blob);
            }
            break;

        default:
            fprintf(stderr, "Invalid operation %#x.\n", operation);
            return EXIT_FAILURE;
    }

    if (!strcmp(output_name, "-"))
    {
        _setmode(1, _O_BINARY);
        fd = 1;
    }
    else if ((fd = open(output_name, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0640)) == -1)
    {
        fprintf(stderr, "Failed to open %s.\n", output_name);
        return EXIT_FAILURE;
    }

    res = write(fd, data, data_size);
    if (res != data_size)
    {
        fprintf(stderr, "Failed to write file.\n");
        return EXIT_FAILURE;
    }

    close(fd);
    return EXIT_SUCCESS;
}
