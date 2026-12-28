"""Small dependency-free XLSX writer for the resource summary table."""
import math
import os
from pathlib import Path
import tempfile
from xml.sax.saxutils import escape
from zipfile import ZipFile, ZIP_DEFLATED


# The single approved resource-report layout; collection and comparison share it.
RESOURCE_GROUPS = ('CPU（%）', '内存（GiB）', 'GPU（%）')
RESOURCE_COLUMNS = ('最大值', '最小值', '平均值', '基线均值', '结论')
REPORT_COLUMNS = ('项目名称', '盘', '次序') + tuple(
    group + field for group in RESOURCE_GROUPS for field in RESOURCE_COLUMNS)


def write_summary(path, records):
    if not records:
        return
    headers = REPORT_COLUMNS
    groups = RESOURCE_GROUPS
    subheaders = [next((h[len(g):] for g in groups if h.startswith(g)), h) for h in headers]
    group_headers = [h if not any(h.startswith(g) for g in groups) else
                     next(g for g in groups if h.startswith(g)) for h in headers]
    subheaders = [{'最大值':'最大', '最小值':'最小', '平均值':'均值'}.get(h,h) for h in subheaders]
    merges = []


    def column(number):
        name = ''
        while number:
            number, remainder = divmod(number - 1, 26)
            name = chr(65 + remainder) + name
        return name

    rows = []
    for index, values in enumerate([group_headers, subheaders] + [[r.get(k) for k in headers] for r in records], 1):
        cells = []
        for col, value in enumerate(values, 1):
            ref = f'{column(col)}{index}'
            if index == 1 and col > 1 and group_headers[col-1] == group_headers[col-2]:
                cells.append(f'<c r="{ref}" s="1"/>')
                continue
            if index == 2 and col <= 3:
                cells.append(f'<c r="{ref}" s="1"/>')
                continue
            if value is None:
                cells.append(f'<c r="{ref}" s="0"/>')
                continue
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                if not math.isfinite(value):
                    continue
                style = 2
                cells.append(f'<c r="{ref}" s="{style}"><v>{value}</v></c>')
            else:
                text = ''.join(c for c in str(value) if c in '\t\n\r' or 32 <= ord(c) <= 0xD7FF or 0xE000 <= ord(c) <= 0xFFFD or 0x10000 <= ord(c) <= 0x10FFFF)
                cells.append(f'<c r="{ref}" s="{1 if index == 1 else 6 if index == 2 and value == "结论" else 3 if index == 2 else 4 if value == "通过" else 5 if value == "超限" else 7 if col == 1 else 0}" t="inlineStr"><is><t xml:space="preserve">{escape(text)}</t></is></c>')
        rows.append(f'<row r="{index}" ht="{24 if index <= 2 else 21}" customHeight="1">' + ''.join(cells) + '</row>')
    ns = 'http://schemas.openxmlformats.org/spreadsheetml/2006/main'
    rel = 'http://schemas.openxmlformats.org/officeDocument/2006/relationships'
    last = f'{column(len(headers))}{len(records) + 2}'
    for g in groups:
        indexes = [i+1 for i,h in enumerate(headers) if h.startswith(g)]
        merges.append(f'<mergeCell ref="{column(indexes[0])}1:{column(indexes[-1])}1"/>')
    for col in [1,2,3]:
        merges.append(f'<mergeCell ref="{column(col)}1:{column(col)}2"/>')
    merge_xml = f'<mergeCells count="{len(merges)}">' + ''.join(merges) + '</mergeCells>'
    files = {
        '[Content_Types].xml': '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/></Types>',
        '_rels/.rels': f'<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="{rel}/officeDocument" Target="xl/workbook.xml"/></Relationships>',
        'xl/workbook.xml': f'<workbook xmlns="{ns}" xmlns:r="{rel}"><sheets><sheet name="资源统计" sheetId="1" r:id="rId1"/></sheets></workbook>',
        'xl/_rels/workbook.xml.rels': f'<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="{rel}/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="{rel}/styles" Target="styles.xml"/></Relationships>',
        'xl/styles.xml': f'<styleSheet xmlns="{ns}">'
            '<fonts count="5"><font><sz val="10"/><name val="Microsoft YaHei"/></font>'
            '<font><b/><sz val="10"/><name val="Microsoft YaHei"/></font>'
            '<font><b/><color rgb="FFFFFFFF"/><sz val="10"/><name val="Microsoft YaHei"/></font>'
            '<font><color rgb="FF006100"/><sz val="10"/><name val="Microsoft YaHei"/></font>'
            '<font><color rgb="FF9C0006"/><sz val="10"/><name val="Microsoft YaHei"/></font></fonts>'
            '<fills count="7"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill>'
            '<fill><patternFill patternType="solid"><fgColor rgb="FFDFE1E4"/></patternFill></fill>'
            '<fill><patternFill patternType="solid"><fgColor rgb="FFC6EFCE"/></patternFill></fill>'
            '<fill><patternFill patternType="solid"><fgColor rgb="FFFFC7CE"/></patternFill></fill>'
            '<fill><patternFill patternType="solid"><fgColor rgb="FFB0B4BB"/></patternFill></fill>'
            '<fill><patternFill patternType="solid"><fgColor rgb="FFF46A6A"/></patternFill></fill></fills>'
            '<borders count="2"><border/><border>'
            '<left style="thin"><color rgb="FF8E9298"/></left><right style="thin"><color rgb="FF8E9298"/></right>'
            '<top style="thin"><color rgb="FF8E9298"/></top><bottom style="thin"><color rgb="FF8E9298"/></bottom><diagonal/></border></borders>'
            '<cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>'
            '<cellXfs count="8">' + ''.join(
                f'<xf numFmtId="{fmt}" fontId="{font}" fillId="{fill}" borderId="1" xfId="0" applyAlignment="1" applyBorder="1" applyFill="1" applyNumberFormat="1">'
                f'<alignment horizontal="{align}" vertical="center" wrapText="1"/></xf>'
                for fmt,font,fill,align in [(0,0,0,'center'),(0,1,2,'center'),(2,0,0,'center'),
                    (0,1,5,'center'),(0,3,3,'center'),(0,4,4,'center'),(0,2,6,'center'),(0,0,0,'left')])
            + '</cellXfs><cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles></styleSheet>',
        'xl/worksheets/sheet1.xml': f'<worksheet xmlns="{ns}"><sheetPr><pageSetUpPr fitToPage="1"/></sheetPr><dimension ref="A1:{last}"/><sheetViews><sheetView workbookViewId="0" showGridLines="0" zoomScale="85"><pane ySplit="2" topLeftCell="A3" activePane="bottomLeft" state="frozen"/></sheetView></sheetViews><cols><col min="1" max="1" width="36" customWidth="1"/><col min="2" max="3" width="9" customWidth="1"/><col min="4" max="{len(headers)}" width="10" customWidth="1"/></cols><sheetData>' + ''.join(rows) + f'</sheetData><autoFilter ref="A2:{last}"/>{merge_xml}<pageMargins left="0.25" right="0.25" top="0.4" bottom="0.4" header="0.2" footer="0.2"/><pageSetup orientation="landscape" paperSize="9" fitToWidth="1" fitToHeight="0"/></worksheet>',
    }
    path = Path(path)
    fd, temporary = tempfile.mkstemp(suffix='.xlsx', dir=path.parent)
    os.close(fd)
    try:
        with ZipFile(temporary, 'w', ZIP_DEFLATED) as archive:
            for name, content in files.items():
                archive.writestr(name, '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>' + content)
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)
