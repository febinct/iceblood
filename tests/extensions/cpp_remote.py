"""Exercise signed provider COPY registrations offline, with no secrets."""

from pathlib import Path
import sys

from check import cli


def gdrive(run):
    sql = "copy (select 'hello' as title) to 'gdrive://Team/Book' (format sheet_range"
    run(sql + ")", error="needs RANGE")
    run(sql + ", range 'Tab!A1', overwrite, append)", error="exclude each other")
    run(sql + ", range 'Tab!A1', __gdrive_in_place true)", error="reserved COPY option")
    run(sql + ", range 'Tab!A1', create false, header true)", error="no gdrive secret configured")
    run("set enable_external_access=false; " + sql + ")", error="external access is disabled")


def sharepoint(run):
    run("copy (select 'x' as title) to 'Share/Plan.xlsx' (format excel_table)", error="needs TABLE")
    run("copy (select 'x' as title) to 'sharepoint://Share/Plan.xlsx' (format excel_range)", error="needs RANGE")
    run("copy (select 'x' as title) to 'Book' (format onenote)", error="OneNote target")
    run("copy (select 'x' as title) to 'Book/Section' (format onenote, overwrite)", error="OVERWRITE is not supported")
    run("copy (select 'x' as title) to 'Orders' (format sharepoint_list)", error="no `sharepoint` secret configured")
    run("set disabled_filesystems='LocalFileSystem'; copy (select 'x' as title) to 'Orders' (format sharepoint_list)",
        error="no `sharepoint` secret configured")
    run("set disabled_filesystems='HTTPFileSystem'; copy (select 'x' as title) to 'Orders' (format sharepoint_list)",
        error="has been disabled")


def feishu_bitable(run):
    sql = "copy (select 'x' as title) to 'appABC' (format feishu_bitable"
    run(sql + ")", error="requires a table_id")
    run(sql + ", batch_size 501)", error="between 1 and 500")
    run(sql + ", user_id_type 'other')", error="must be one of")
    run(sql + ", table_id 'tblABC')", error="no TYPE feishu secret")
    run("copy (select 'x' as title) to 'https://team.feishu.cn/base/appABC?table=tblABC' (format feishu_bitable)",
        error="no TYPE feishu secret")
    run("copy (select 'x' as title) to 'https://other.invalid/base/appABC' (format feishu_bitable)",
        error="writing to a web server")


def checks(binary, adapter, *packages):
    for package in packages:
        run = cli(binary, f"{Path(adapter).resolve()}={Path(package).resolve()}", workers=1)
        {"gdrive": gdrive, "sharepoint": sharepoint, "feishu_bitable": feishu_bitable}[Path(package).stem](run)


if __name__ == "__main__":
    checks(*sys.argv[1:])
