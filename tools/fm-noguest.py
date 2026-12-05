"""Drop the ARM32 guest packages (*.guest*.cab) from a Microsoft feature manifest.

usage: fm-noguest.py IN.xml OUT.xml

The 14901 kit's feature manifests pull in the 32-bit ARM guest (SysArm32/WoW) packages for every image; Tensor G3's
Cortex-A715 and X3 cores have no AArch32, so the image is built without them.
"""
import re, sys
import xml.etree.ElementTree as ET

NS = 'http://schemas.microsoft.com/embedded/2004/10/ImageUpdate'
ET.register_namespace('', NS)
ET.register_namespace('xsi', 'http://www.w3.org/2001/XMLSchema-instance')
ET.register_namespace('xsd', 'http://www.w3.org/2001/XMLSchema')

tree = ET.parse(sys.argv[1])
n = 0
for parent in tree.getroot().iter():
    for child in list(parent):
        if child.tag == '{%s}PackageFile' % NS and re.search(r'\.guest.*\.cab$', child.get('Name', ''), re.I):
            parent.remove(child)
            n += 1
tree.write(sys.argv[2], encoding='utf-8', xml_declaration=True)
print('%s: %d guest packages removed' % (sys.argv[2], n))
