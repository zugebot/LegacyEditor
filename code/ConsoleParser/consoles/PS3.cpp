#include "PS3.hpp"

#include "include/pfd/pfd.hpp"
#include "include/sfo/sfo.hpp"
#include "include/tinf/tinf.h"

#include "common/utils.hpp"
#include "include/png/crc.hpp"

#include "code/SaveFile/stateSettings.hpp"
#include "code/SaveFile/writeSettings.hpp"
#include "code/SaveFile/SaveProject.hpp"
#include "code/SaveFile/fileListing.hpp"


namespace editor {

    int PS3::inflateFromLayout(SaveProject& saveProject, const fs::path& theFilePath) {
        m_filePath = theFilePath;

        int status = inflateListing(saveProject);
        if (status != 0) {
            printf("failed to extract listing\n");
            return status;
        }

        readFileInfo(saveProject);
        readParamSfo(saveProject);

        return SUCCESS;
    }

    /// ps3 writeFile files don't need decompressing\n
    /// TODO: figure out if this comment is actually important or not
    /// TODO: check from regionFile chunk what console it is if uncompressed
    int PS3::inflateListing(SaveProject& saveProject) {
        Buffer dest;


        if (!saveProject.m_stateSettings.isCompressed()) {
            dest = readRaw(m_filePath);
        } else {
            Buffer src;
            DataReader reader;
            try {
                src = DataReader::readFile(m_filePath);
                reader = DataReader(src.span(), Endian::Big);
                if (reader.size() < 12) {
                    return printf_err(FILE_ERROR, ERROR_5);
                }
            } catch (const std::exception& e) {
                return printf_err(FILE_ERROR, ERROR_4, m_filePath.string().c_str());
            }

            if (u32 dst_size = reader.read<u64>();
                    !dest.allocate(dst_size)) {
                return printf_err(MALLOC_FAILED, ERROR_1, dst_size);
            }

            int status = tinf_uncompress(dest.data(), dest.size_ptr(), src.data() + 12, src.size() - 12);
            if (status != 0) {
                return -1;
            }
            if (dest.empty()) {
                return printf_err(DECOMPRESS, "%s", ERROR_3);
            }
        }


        int status = FileListing::readListing(saveProject, dest, m_console);
        if (status != 0) {
            return -1;
        }

        return SUCCESS;
    }


    // TODO: make it return a status!
    // TODO: it should read more than just this probably!
    int PS3::readParamSfo(SaveProject& saveProject) {
        fs::path sfoFilePath = m_filePath.parent_path();
        sfoFilePath /= "PARAM.SFO";

        if (!fs::exists(sfoFilePath)) {
            saveProject.m_displayMetadata.worldName = L"New World";
            return SUCCESS;
        }

        // TODO: make it cache the ACCOUNT_ID for later converting
        SFOManager mainSFO(sfoFilePath.string());
        std::string subTitle = mainSFO.getStringAttribute("SUB_TITLE").value_or("New World");
        const std::wstring subtitle = stringToWstring(subTitle);
        saveProject.m_displayMetadata.worldName = subtitle;

        return SUCCESS;
    }


    int PS3::deflateToSave(SaveProject& saveProject, WriteSettings& theSettings) const {
        int status;
        fs::path rootPath = theSettings.getInFolderPath();


        // FIND PRODUCT CODE
        auto productCode = theSettings.m_productCodes.getPS3();
        std::string strProductCode = PS3Mapper.toString(productCode);
        std::string strCurrentTime = getCurrentDateTimeString();
        std::string folderName = strProductCode + "--" + strCurrentTime;
        rootPath /= folderName;
        fs::create_directories(rootPath);


        // FILE INFO
        fs::path fileInfoPath = rootPath / "THUMB";
        Buffer fileInfoData = saveProject.m_displayMetadata.write(m_console);
        try {
            DataWriter::writeFile(fileInfoPath, fileInfoData.span());
        } catch(const std::exception& error) {
            return printf_err(status,
                              "failed to write fileInfo to \"%s\"\n",
                              fileInfoPath.string().c_str());
        }



        // ICON0.PNG
        fs::path icon0pngPath = rootPath / "ICON0.PNG";
        if (saveProject.m_displayMetadata.icon0png.m_data == nullptr) {
            Picture fileInfoPng;
            fileInfoPng.loadFromFile(fileInfoPath.string().c_str());
            saveProject.m_displayMetadata.icon0png.allocate(320, 176, 4);
            saveProject.m_displayMetadata.icon0png.fillColor(0, 0, 0);
            saveProject.m_displayMetadata.icon0png.placeAndStretchSubImage(&fileInfoPng, 72, 0, 176, 176);
        }
        saveProject.m_displayMetadata.icon0png.saveWithName(icon0pngPath.string());


        // GAMEDATA
        fs::path gameDataPath = rootPath / "GAMEDATA";
        Buffer inflatedData = FileListing::writeListing(saveProject, theSettings);
        Buffer deflatedData;

        status = deflateListing(gameDataPath, inflatedData, deflatedData);
        if (status != 0) return printf_err(status,
                                           "failed to write fileListing\n");
        theSettings.setOutFilePath(gameDataPath);
        printf("[*] gamedata final size: %u\n", deflatedData.size());


        // METADATA, which a PS3 needs encrypted. The bytes after the numbers are zeros.
        ParamPFD paramPfd = ParamPFD::create({"PARAM.SFO", "METADATA"});
        paramPfd.secureID = MINECRAFT_PS3_SECURE_ID;
        fs::path metadataPath = rootPath / "METADATA";
        c_u32 crc1 = crc(deflatedData.data(), deflatedData.size());
        c_u32 crc2 = crc(fileInfoData.data(), fileInfoData.size());
        DataWriter managerMETADATA(256, Endian::Big);
        managerMETADATA.write<u32>(3);
        managerMETADATA.write<u32>(deflatedData.size());
        managerMETADATA.write<u32>(fileInfoData.size());
        managerMETADATA.write<u32>(crc1);
        managerMETADATA.write<u32>(crc2);
        managerMETADATA.writePad(256 - managerMETADATA.size());
        try {
            const auto encrypted = paramPfd.encrypt("METADATA", managerMETADATA.span());
            paramPfd.sign("METADATA", encrypted);
            DataWriter::writeFile(metadataPath, encrypted);
        } catch(const std::exception& error) {
            return printf_err(FILE_ERROR,
                              "failed to write metadata to \"%s\"\n",
                              metadataPath.string().c_str());
        }


        // PARAM.SFO
        // TODO: PARAMS has the user ID at 24 and 44, the PSID at 28 and the ACCOUNT_ID as text at 48.
        //       They are left empty, as is ACCOUNT_ID.
        std::string params(1024, '\0');
        params[0] = 1;
        params[1] = 5;
        params[2] = 1;
        params[3] = 2;
        params[4] = 2;
        params[12] = 1;
        params[20] = 1;
        fs::path sfoPath = rootPath / "PARAM.SFO";
        SFOManager sfo;
        sfo.addParam(eSFO_FMT::UTF8_SPECIAL, "ACCOUNT_ID", std::string(8, '\0'), 16);
        sfo.addParam(eSFO_FMT::INT, "ATTRIBUTE", "0");
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "CATEGORY", "SD");
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "DETAIL", " ");
        sfo.addParam(eSFO_FMT::UTF8_SPECIAL, "PARAMS", params);
        sfo.addParam(eSFO_FMT::UTF8_SPECIAL, "PARAMS2", std::string(12, '\0'));
        sfo.addParam(eSFO_FMT::INT, "PARENTAL_LEVEL", "0");
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "SAVEDATA_DIRECTORY", folderName, 64);
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "SAVEDATA_LIST_PARAM", "4");
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "SUB_TITLE", wStringToString(saveProject.m_displayMetadata.worldName));
        std::string title = "Minecraft: PlayStation®3 Edition";
        if (productCode == ePS3ProductCode::BLES01976 ||
            productCode == ePS3ProductCode::BLUS31426) {
            title += " (" + PS3Mapper.toString(productCode) + ")";
        }
        sfo.addParam(eSFO_FMT::UTF8_NORMAL, "TITLE", title);
        sfo.setMagic(eSFO_MAGIC::PS3_HDD);
        sfo.saveToFile(sfoPath.string());


        // PARAM.PFD, last as it signs PARAM.SFO and METADATA
        fs::path pfdPath = rootPath / "PARAM.PFD";
        try {
            paramPfd.sign("PARAM.SFO", DataReader::readFile(sfoPath).span());
            DataWriter::writeFile(pfdPath, paramPfd.serialize());
        } catch(const std::exception& error) {
            return printf_err(FILE_ERROR,
                              "failed to write PARAM.PFD to \"%s\"\n",
                              pfdPath.string().c_str());
        }


        return SUCCESS;
    }


    /// The game reads and writes GAMEDATA uncompressed.
    int PS3::deflateListing(const fs::path& gameDataPath, Buffer& inflatedData, Buffer& deflatedData) const {
        deflatedData = std::move(inflatedData);

        try {
            DataWriter::writeFile(gameDataPath, deflatedData.span());
        } catch (const std::exception& e) {
            return printf_err(FILE_ERROR,
                              "failed to write savefile to \"%s\"\n",
                              gameDataPath.string().c_str());
        }

        return SUCCESS;
    }


    std::optional<fs::path> PS3::getFileInfoPath(SaveProject& saveProject) const {
        fs::path folderPath = m_filePath.parent_path();
        return folderPath / "THUMB";
    }
}
