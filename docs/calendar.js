// Shared by the browser and unattended Studio pulls via QuickJS.
function calendarPlan({date, width:w, height:h, accent, holidays, title, target, usage}) {
  const [year, month, today] = date.split("-").map(Number);
  const first = new Date(Date.UTC(year, month-1, 1)).getUTCDay();
  const count = new Date(Date.UTC(year, month, 0)).getUTCDate();
  const rows = Math.max(5, Math.ceil((count + first) / 7));
  const portrait = w < h;
  const red = "#c42e21", black = "#1f192b", white = "#ffffff", blue = "#1945aa", yellow = "#f0d307";
  const commands = [];
  const box = (x,y,width,height,color) => commands.push(["box",x,y,width,height,color]);
  const label = (x,y,size,color,text,maxWidth,align="center") =>
    commands.push(["text",x,y,size,color,String(text),maxWidth,align]);
  const days = [], events = [];
  for (let day=1; day<=count; day++) {
    const lunar = Solar.fromYmd(year, month, day).getLunar();
    const lm = lunar.getMonthInChinese().replace("闰","閏").replace("腊","臘") + "月";
    const ld = lunar.getDayInChinese();
    const key = date.slice(0,7).replace("-","") + String(day).padStart(2,"0");
    const name = holidays[key];
    if (name) events.push({day,name});
    days.push({day, lunar:lunar.getDay() === 1 ? lm : ld, full:lm+ld, name});
  }
  const todayWday = (first + today - 1) % 7;
  const bg = (todayWday === 0 || days[today - 1].name) ? red : blue;
  const fg = white;
  const header = portrait ? 114 : 76;
  box(0,0,w,h,white);
  box(0,0,w,header,bg);
  const months = "January February March April May June July August September October November December".split(" ");
  const weekday = "日一二三四五六"[(first+today-1)%7];
  if (portrait) {
    label(16,34,39,fg,months[month-1]+" "+year,324,"left");
    label(16,85,27,fg,"星期"+weekday+"   農曆 "+days[today-1].full,332,"left");
    label(410,57,94,fg,today,122);
  } else {
    label(16,38,34,fg,months[month-1]+" "+year,277,"left");
    label(308,38,25,fg,"星期"+weekday+"   農曆 "+days[today-1].full,300,"left");
    label(662,38,64,fg,today,94);
  }
  const footer = title ? (portrait ? 44 : 34) : 0;
  const hasUsage = !!(usage && usage.enabled);
  const usageH = hasUsage ? (portrait ? 116 : 82) : 0;
  const line = portrait ? 34 : 27;
  const keyHeight = events.length ? Math.ceil(events.length/2)*line+12 : 0;
  const top = header+(portrait?51:36);
  const bottom = h-footer-usageH-keyHeight-6;
  const rowH = (bottom-top)/rows, colW = (w-4)/7;
  const ink = i => i===0 ? red : black;
  let agyResetDay = 0;
  if (hasUsage && Number(usage.agy_wk_ts) > 1700000000) {
    const rd = new Date((Number(usage.agy_wk_ts) + 8 * 3600) * 1000);
    if (rd.getUTCFullYear() === year && rd.getUTCMonth() + 1 === month) {
      agyResetDay = rd.getUTCDate();
    }
  }
  Array.from("日一二三四五六").forEach((wd,i) =>
    label(2+(i+.5)*colW,(header+top)/2,portrait?28:22,ink(i),wd,colW));
  box(8,top-2,w-16,2,black);
  for (const d of days) {
    const index = first+d.day-1, col = index%7;
    const x = 2+(col+.5)*colW, y = top+(Math.floor(index/7)+.5)*rowH;
    const selected = d.day===today;
    const isAgyRst = d.day===agyResetDay;
    if (selected) box(Math.round(x-colW/2)+2,Math.round(y-rowH/2)+2,
                      Math.floor(colW)-4,Math.floor(rowH)-4,yellow);
    const size = Math.min(portrait?44:36,Math.floor(rowH*.53));
    const small = Math.min(portrait?25:21,Math.floor(rowH*.34));
    const dayCol = isAgyRst ? blue : d.name ? red : selected ? black : ink(col);
    label(x,y-small*.58,size,dayCol,d.day,colW-6);
    label(x,y+size*.49,small,black,d.lunar,colW-6);
    if (d.name) box(Math.round(x+colW/2)-9,Math.round(y-rowH/2)+5,7,7,red);
    if (isAgyRst) box(d.name ? Math.round(x-colW/2)+4 : Math.round(x+colW/2)-9,Math.round(y-rowH/2)+5,7,7,blue);
  }
  if (events.length) box(10,bottom+3,w-20,3,red);
  events.forEach(({day,name},i) => {
    const x = 12+(i%2)*w/2, y = bottom+10+(Math.floor(i/2)+.5)*line;
    label(x,y,portrait?23:20,red,day+"  "+name,(events.length===1?w:w/2)-22,"left");
  });
  if (hasUsage) {
    const uy = h - footer - usageH;
    const half = Math.floor(w / 2);
    const pad = 12;
    const colW2 = half - pad - 10;
    const clampPct = v => Math.max(0, Math.min(100, Math.round(Number(v) || 0)));
    const drawBar = (x, y, bw, bh, pct, fill) => {
      box(x, y, bw, bh, black);
      box(x + 1, y + 1, Math.max(0, bw - 2), Math.max(0, bh - 2), white);
      const fw = Math.round((bw - 2) * pct / 100);
      if (fw > 0) box(x + 1, y + 1, fw, Math.max(0, bh - 2), fill);
    };
    const drawSide = (x0, sideTitle, tag, accentCol, rowsData, isRemaining) => {
      const hSize = portrait ? 17 : 14;
      const tSize = portrait ? 15 : 13;
      const barH = portrait ? 10 : 7;
      label(x0, uy + (portrait ? 18 : 14), hSize, accentCol, sideTitle, colW2 - 52, "left");
      label(x0 + colW2, uy + (portrait ? 18 : 14), portrait ? 13 : 11, black, tag, 52, "right");
      rowsData.forEach((r, idx) => {
        const pct = clampPct(r.pct);
        const ry = uy + (portrait ? (idx === 0 ? 42 : 80) : (idx === 0 ? 32 : 58));
        const by = ry + (portrait ? 12 : 9);
        const fill = isRemaining
          ? (pct <= 15 ? red : pct <= 30 ? yellow : blue)
          : (pct >= 80 ? red : pct >= 60 ? yellow : blue);
        label(x0, ry, tSize, black, r.lbl + " " + pct + "%", colW2 * 0.38, "left");
        if (r.rst) label(x0 + colW2, ry, portrait ? 13 : 11, r.rstCol || accentCol, r.rst, colW2 * 0.64, "right");
        drawBar(x0, by, colW2, barH, pct, fill);
      });
    };
    box(10, uy + 2, w - 20, 2, black);
    box(half - 1, uy + 10, 2, usageH - 16, black);
    drawSide(pad, "GEMINI", "USED", blue, [
      { lbl: "5h", pct: usage.gem_cur, rst: usage.gem_cur_rst || "" },
      { lbl: "Wk", pct: usage.gem_wk,  rst: usage.gem_wk_rst || "" },
    ], false);
    drawSide(half + 10, "AGY", "LEFT", black, [
      { lbl: "5h", pct: usage.agy_5h, rst: usage.agy_5h_rst || "" },
      { lbl: "Wk", pct: usage.agy_wk, rst: usage.agy_wk_rst || "", rstCol: blue },
    ], true);
  }
  if (title) {
    const diff = Math.round((Date.parse(target)-Date.parse(date))/86400000);
    const suffix = !Number.isFinite(diff) ? "" : diff===0 ? " · Today" :
      " · "+Math.abs(diff)+(Math.abs(diff)===1?" day":" days")+(diff>0?" left":" ago");
    box(12,h-footer+2,w-24,footer-10,"#f0d307");
    label(w/2,h-footer/2-2,portrait?20:17,black,title+suffix,w-46);
  }
  return {commands,events,days};
}
