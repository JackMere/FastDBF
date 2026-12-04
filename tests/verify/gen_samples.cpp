// 生成样例 DBF 文件（小尺寸，可直接提交到仓库）
//
// 用途：让使用者在没有原始业务数据的情况下也能：
//   - 检查 FDBF.h 读写的文件格式是否符合预期
//   - 用第三方工具（dbflint.py / DBF Viewer）独立验证
//
// 用法: gen_samples <输出目录>

#include "../../FDBF.h"
#include "../bench/demo_schema.h"

#include <cstdio>
#include <string>

static bool GenOne(const std::string& path, unsigned char ver, int nRows,
                   const char* updateDate)
{
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(path, DemoFields(), ver) != CIDbf::DBF_SUCC)
    {
        printf("Create failed: %s\n", path.c_str());
        return false;
    }
    if (nRows > 0)
    {
        if (d.PrepareAppend((size_t)nRows) != CIDbf::DBF_SUCC)
        {
            printf("PrepareAppend failed: %s\n", path.c_str());
            d.Close();
            return false;
        }
        for (int r = 0; r < nRows; ++r) DemoWriteRow(d, r, r);
        if (d.WriteCommit() != CIDbf::DBF_SUCC || d.FileCommit() != CIDbf::DBF_SUCC)
        {
            printf("Commit failed: %s\n", path.c_str());
            d.Close();
            return false;
        }
    }
    d.Close();
    printf("  %-24s ver=0x%02X rows=%-4d %s\n", path.c_str(), ver, nRows, updateDate);
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        printf("usage: gen_samples <outdir>\n");
        return 2;
    }
    std::string dir = argv[1];

    printf("== 生成样例 DBF ==\n");

    // 空表（仅有结构）—— 最适合做模板
    if (!GenOne(dir + "/sample_empty.dbf", FV_FB3, 0, "空表模板")) return 1;

    // 小数据量：便于人工查看内容
    if (!GenOne(dir + "/sample_3rows.dbf", FV_FB3, 3, "3 行样例")) return 1;

    // 100 行：够做格式校验与解析器测试
    if (!GenOne(dir + "/sample_100rows.dbf", FV_FB3, 100, "100 行样例")) return 1;

    // VFP 版本：带 263 字节头部备注区，验证版本兼容
    if (!GenOne(dir + "/sample_vfp_10rows.dbf", FV_VFP, 10, "VFP 版本")) return 1;

    printf("\n完成\n");
    return 0;
}
