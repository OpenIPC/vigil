// SPDX-License-Identifier: GPL-3.0-or-later
// login.js: the sign-in page's few texts in the other languages
// (docs/i18n.md) and its choice of them. Not i18n.js, whose table is every
// page's. web.c writes the language into <html lang>; without this script
// the page is English and signs in all the same.
'use strict';
(function () {
  var W = {
    es: ['Iniciar sesión', 'Usuario', 'Contraseña', 'Mantener la sesión en este dispositivo',
      'Usuario o contraseña incorrectos.', 'Este inicio de sesión no viene de esta página.',
      'El grabador acaba de arrancar: inténtelo de nuevo en unos segundos.', 'Demasiados intentos fallidos: espere $1 s.'],
    pt: ['Entrar', 'Usuário', 'Senha', 'Manter a sessão neste dispositivo',
      'Usuário ou senha incorretos.', 'Este acesso não veio desta página.',
      'O gravador acabou de iniciar: tente de novo em alguns segundos.', 'Muitas tentativas sem sucesso: aguarde $1 s.'],
    ru: ['Вход', 'Пользователь', 'Пароль', 'Не выходить на этом устройстве',
      'Неверное имя пользователя или пароль.', 'Этот вход выполнен не с этой страницы.',
      'Регистратор только что запустился: повторите через несколько секунд.', 'Слишком много неудачных попыток: подождите $1 с.'],
    zh: ['登录', '用户名', '密码', '在此设备上保持登录',
      '用户名或密码错误。', '此登录请求不是来自本页面。', '录像机刚刚启动：请几秒后重试。', '失败次数过多：请等待 $1 秒。']
  };
  var EN = ['Sign in', 'Username', 'Password', 'Stay signed in on this device',
    'Wrong user name or password.', 'This login did not come from this page.',
    'The recorder has just started: try again in a few seconds.'];
  var l = document.documentElement.lang, t = W[l], $ = function (s) { return document.querySelector(s); };
  if (t) {
    document.title = t[0] + ' · OpenIPC';
    $('button').textContent = t[0];
    $('label[for=user]').textContent = t[1];
    $('label[for=password]').textContent = t[2];
    $('.check').lastChild.data = ' ' + t[3];
    var e = $('.err');
    if (e) {
      var i = EN.indexOf(e.textContent), w = /(\d+) s\b/.exec(e.textContent);
      if (i > 3) e.textContent = t[i];
      else if (w) e.textContent = t[7].replace('$1', w[1]);
    }
  }
  // The name and the choice as last sent from this browser, a failed try's
  // too (the port is part of localStorage's origin, so each recorder has
  // its own); never the password.
  var user = $('#user'), keep = $('#remember'), KEY = 'vigil_login';
  try {
    var last = JSON.parse(localStorage.getItem(KEY) || '{}');
    if (last.user && !user.value) {
      user.value = last.user;
      $('#password').focus();
    }
    keep.checked = !!last.keep;
    $('form').addEventListener('submit', function () {
      try { localStorage.setItem(KEY, JSON.stringify({ user: user.value, keep: keep.checked })); } catch (e) { /* full, or off */ }
    });
  } catch (e) { /* no storage: the page as it is */ }
  var sel = document.createElement('select');
  sel.id = 'lang';
  sel.setAttribute('aria-label', 'Language');
  [['en', 'English'], ['es', 'Español'], ['pt', 'Português'], ['ru', 'Русский'], ['zh', '简体中文']].forEach(function (x) {
    var o = document.createElement('option');
    o.value = x[0];
    o.lang = x[0];
    o.textContent = x[1];
    sel.appendChild(o);
  });
  sel.value = l;
  sel.onchange = function () {
    document.cookie = 'vigil_lang=' + sel.value + '; Path=/; SameSite=Strict; Max-Age=31536000';
    location.href = '/login';
  };
  $('.langs').appendChild(sel);
})();
