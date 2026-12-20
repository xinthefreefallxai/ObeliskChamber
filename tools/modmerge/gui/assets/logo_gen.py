# Fateloom logo concepts (our own drawings), rendered with rsvg-convert
BG="#151B2F"; DEEP="#0E1322"; PANEL="#1F2741"; GOLD="#D8B36A"; PARCH="#EDE3CC"
CRIM="#B8434A"; TEAL="#4FA3A5"; VIO="#8A6BBE"; SAGE="#7FB07A"
# the four obelisk colours (from Kai's screenshot of the obelisk hall)
OB_BLUE="#4F86E0"; OB_SILVER="#C4BCEB"; OB_GOLD="#E8B23A"; OB_MAG="#C25BC0"
WEFT=[OB_BLUE,OB_SILVER,OB_GOLD,OB_MAG]
WARP="#EDE3CC"

def woven(cx,cy,size,n=5,gap=0.18,clip="diamond",outline=True,idp="a"):
    """warp (vertical, parchment) and weft (horizontal, coloured) bands, over-under, clipped to a diamond"""
    s=size; x0=cx-s/2; y0=cy-s/2; step=s/n; w=step*(1-gap)
    out=[]
    cid=f"clip{idp}"
    if clip=="diamond":
        pts=f"{cx},{cy-s/2} {cx+s/2},{cy} {cx},{cy+s/2} {cx-s/2},{cy}"
        out.append(f'<clipPath id="{cid}"><polygon points="{pts}"/></clipPath>')
    else:
        r=s*0.16
        out.append(f'<clipPath id="{cid}"><rect x="{x0}" y="{y0}" width="{s}" height="{s}" rx="{r}"/></clipPath>')
    g=[f'<g clip-path="url(#{cid})" transform="rotate(0 {cx} {cy})">']
    g.append(f'<rect x="{x0}" y="{y0}" width="{s}" height="{s}" fill="{DEEP}"/>')
    for j in range(n):  # weft under everything first
        y=y0+j*step+(step-w)/2
        g.append(f'<rect x="{x0}" y="{y}" width="{s}" height="{w}" fill="{WEFT[j%len(WEFT)]}"/>')
    for i in range(n):  # warp
        x=x0+i*step+(step-w)/2
        g.append(f'<rect x="{x}" y="{y0}" width="{w}" height="{s}" fill="{PARCH}"/>')
        g.append(f'<rect x="{x+w*0.78}" y="{y0}" width="{w*0.22}" height="{s}" fill="#000" opacity="0.10"/>')
    for i in range(n):  # weft over warp where (i+j) odd
        for j in range(n):
            if (i+j)%2==1:
                x=x0+i*step+(step-w)/2; y=y0+j*step+(step-w)/2
                g.append(f'<rect x="{x-1}" y="{y}" width="{w+2}" height="{w}" fill="{WEFT[j%len(WEFT)]}"/>')
                g.append(f'<rect x="{x-1}" y="{y+w*0.75}" width="{w+2}" height="{w*0.25}" fill="#000" opacity="0.14"/>')
    g.append('</g>')
    out+=g
    if outline:
        if clip=="diamond":
            out.append(f'<polygon points="{pts}" fill="none" stroke="{GOLD}" stroke-width="{s*0.035}" stroke-linejoin="round"/>')
        else:
            out.append(f'<rect x="{x0}" y="{y0}" width="{s}" height="{s}" rx="{s*0.16}" fill="none" stroke="{GOLD}" stroke-width="{s*0.035}"/>')
    return "\n".join(out)

def concept_a(cx,cy,s,idp="a"):
    # Loom crest: four weft threads in the four obelisk colours, woven square turned 45 degrees
    import math
    side=s/math.sqrt(2)
    inner=woven(cx,cy,side,4,0.16,"square",False,idp).replace(f'rx="{side*0.16}"','rx="0"')
    pts=f"{cx},{cy-s/2} {cx+s/2},{cy} {cx},{cy+s/2} {cx-s/2},{cy}"
    return (f'<g transform="rotate(45 {cx} {cy})">{inner}</g>'
            f'<polygon points="{pts}" fill="none" stroke="{GOLD}" stroke-width="{s*0.035}" stroke-linejoin="round"/>')

def concept_b(cx,cy,s,idp="b"):
    # Fate spindle: shaft, whorl, three threads converging into one gold thread
    o=[]
    top=cy-s*0.48; bot=cy+s*0.48
    for k,(c,dx) in enumerate([(CRIM,-0.36),(TEAL,0.0),(VIO,0.36)]):
        o.append(f'<path d="M {cx+dx*s} {cy-s*0.42} C {cx+dx*s} {cy-s*0.05}, {cx} {cy-s*0.12}, {cx} {cy+s*0.06}" fill="none" stroke="{c}" stroke-width="{s*0.055}" stroke-linecap="round"/>')
    # spiral wraps on shaft
    o.append(f'<line x1="{cx}" y1="{cy-s*0.02}" x2="{cx}" y2="{bot}" stroke="{PARCH}" stroke-width="{s*0.045}" stroke-linecap="round"/>')
    for k in range(5):
        y=cy+s*0.06+k*s*0.055
        o.append(f'<ellipse cx="{cx}" cy="{y}" rx="{s*0.11}" ry="{s*0.025}" fill="none" stroke="{GOLD}" stroke-width="{s*0.03}"/>')
    o.append(f'<ellipse cx="{cx}" cy="{cy+s*0.38}" rx="{s*0.2}" ry="{s*0.055}" fill="{GOLD}"/>')
    o.append(f'<circle cx="{cx}" cy="{cy-s*0.44}" r="{s*0.035}" fill="{PARCH}"/>')
    return "\n".join(o)

def concept_c(cx,cy,s,idp="c"):
    # Woven F: an F of two interlaced bands over a gold warp
    o=[]
    b=s*0.16
    x0=cx-s*0.28; y0=cy-s*0.42
    o.append(f'<rect x="{cx-s*0.45}" y="{cy-s*0.45}" width="{s*0.9}" height="{s*0.9}" rx="{s*0.14}" fill="{DEEP}" stroke="{GOLD}" stroke-width="{s*0.03}"/>')
    # stem (parchment)
    o.append(f'<rect x="{x0}" y="{y0+s*0.05}" width="{b}" height="{s*0.76}" rx="{b*0.2}" fill="{PARCH}"/>')
    # top arm crimson goes over stem
    o.append(f'<rect x="{x0-s*0.06}" y="{y0+s*0.1}" width="{s*0.62}" height="{b}" rx="{b*0.2}" fill="{CRIM}"/>')
    # middle arm teal goes under stem
    o.append(f'<rect x="{x0-s*0.06}" y="{y0+s*0.38}" width="{s*0.46}" height="{b}" rx="{b*0.2}" fill="{TEAL}"/>')
    o.append(f'<rect x="{x0}" y="{y0+s*0.36}" width="{b}" height="{b+s*0.04}" fill="{PARCH}"/>')
    return "\n".join(o)

def svg(w,h,body,bg=BG):
    return f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}"><rect width="{w}" height="{h}" fill="{bg}"/>{body}</svg>'

def text(x,y,t,size,fill=PARCH,weight="normal",anchor="middle",family="DejaVu Serif",ls=0):
    return f'<text x="{x}" y="{y}" font-family="{family}" font-size="{size}" font-weight="{weight}" fill="{fill}" text-anchor="{anchor}" letter-spacing="{ls}">{t}</text>'

# concept sheet
W,H=1500,900
body=[text(W/2,70,"Fateloom: logo concepts",38,GOLD,"bold")]
cols=[(250,"A  Loom crest",concept_a,"A woven diamond: the game's threads (cream) crossed by each mod's thread (colours)"),
      (750,"B  Fate spindle",concept_b,"Three mod threads spun into one gold thread"),
      (1250,"C  Woven F",concept_c,"The F of Fateloom, its arms woven through the stem")]
for x,name,fn,desc in cols:
    body.append(f'<rect x="{x-220}" y="110" width="440" height="560" rx="18" fill="{PANEL}"/>')
    body.append(fn(x,330,300,name[0]))
    body.append(text(x,540,name,28,PARCH,"bold"))
    # small sizes
    for k,sz in enumerate([64,32,16]):
        xx=x-110+k*90
        body.append(f'<g>{fn(xx,610,sz,name[0]+str(sz))}</g>')
    w=desc.split(" "); half=len(w)//2 if len(desc)>48 else len(w); body.append(text(x,700," ".join(w[:half]),17,PARCH))
    body.append(text(x,724," ".join(w[half:]),17,PARCH))
# palette
pal=[("Night",BG),("Deep",DEEP),("Panel",PANEL),("Gold trim",GOLD),("Parchment",PARCH),("Obelisk blue",OB_BLUE),("Obelisk silver",OB_SILVER),("Obelisk gold",OB_GOLD),("Obelisk magenta",OB_MAG)]
for k,(n,c) in enumerate(pal):
    x=110+k*150
    body.append(f'<rect x="{x}" y="770" width="110" height="60" rx="10" fill="{c}" stroke="{GOLD}" stroke-width="1"/>')
    body.append(text(x+55,855,n,15,PARCH))
    body.append(text(x+55,875,c,13,"#9aa3bd"))
open("sheet.svg","w").write(svg(W,H,"\n".join(body)))
# app icon (A) on its own, transparent bg
for name,fn in [("icon_a",concept_a)]:
    for sz in [16,24,32,48,64,128,256,512]:
        open(f"{name}_{sz}.svg","w").write(f'<svg xmlns="http://www.w3.org/2000/svg" width="{sz}" height="{sz}" viewBox="0 0 {sz} {sz}">{fn(sz/2,sz/2,sz*0.96,"i"+str(sz))}</svg>')
# wordmark banner with A
body=[concept_a(110,110,170,"w"), text(230,128,"Fateloom",86,PARCH,"bold","start",ls=2), text(234,170,"Weave your mods into one",26,GOLD,"normal","start")]
open("banner.svg","w").write(svg(900,220,"\n".join(body)))
