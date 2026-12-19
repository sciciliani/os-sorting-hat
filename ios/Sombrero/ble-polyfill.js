/*
 * Web Bluetooth for the Sombrero iOS app (same polyfill as the Magic Arts app).
 * Injected before any page script. Implements navigator.bluetooth on top of
 * CoreBluetooth (see BLEBridge.swift), so the existing pages work unchanged.
 */
(function () {
  'use strict';
  if (window.__maBle) return;
  var handler = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.maBle;
  if (!handler) return;

  var BASE = '-0000-1000-8000-00805f9b34fb';
  var NAMES = {
    services: {
      generic_access: 0x1800, generic_attribute: 0x1801, immediate_alert: 0x1802,
      device_information: 0x180a, heart_rate: 0x180d, battery_service: 0x180f,
      human_interface_device: 0x1812, environmental_sensing: 0x181a,
    },
    characteristics: {
      device_name: 0x2a00, appearance: 0x2a01, battery_level: 0x2a19,
      model_number_string: 0x2a24, serial_number_string: 0x2a25,
      firmware_revision_string: 0x2a26, hardware_revision_string: 0x2a27,
      software_revision_string: 0x2a28, manufacturer_name_string: 0x2a29,
    },
    descriptors: {
      'gatt.characteristic_user_description': 0x2901,
      'gatt.client_characteristic_configuration': 0x2902,
    },
  };

  function canonicalUUID(n) {
    return ('00000000' + (n >>> 0).toString(16)).slice(-8) + BASE;
  }

  function resolveUUID(kind, alias) {
    if (typeof alias === 'number') return canonicalUUID(alias);
    if (typeof alias === 'string') {
      var s = alias.toLowerCase();
      if (/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(s)) return s;
      var m = /^(?:0x)?([0-9a-f]{4}|[0-9a-f]{8})$/.exec(s);
      if (m) return canonicalUUID(parseInt(m[1], 16));
      if (Object.prototype.hasOwnProperty.call(NAMES[kind], alias)) return canonicalUUID(NAMES[kind][alias]);
    }
    throw new TypeError('Invalid ' + kind.replace(/s$/, '') + ' name: \'' + alias + '\'.');
  }

  function toDOMException(e) {
    if (e instanceof DOMException || e instanceof TypeError) return e;
    var msg = String((e && e.message) || e);
    var i = msg.indexOf('|');
    if (i < 0) return new DOMException(msg, 'NetworkError');
    var name = msg.slice(0, i), text = msg.slice(i + 1);
    return name === 'TypeError' ? new TypeError(text) : new DOMException(text, name);
  }

  function call(cmd, args) {
    var msg = { cmd: cmd };
    for (var k in args) if (args[k] !== undefined) msg[k] = args[k];
    return handler.postMessage(msg).catch(function (e) { throw toDOMException(e); });
  }

  function toBytes(v) {
    if (v instanceof ArrayBuffer) return new Uint8Array(v);
    if (ArrayBuffer.isView(v)) return new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
    throw new TypeError('Value must be an ArrayBuffer or an ArrayBufferView.');
  }
  function toB64(bytes) {
    var s = '';
    for (var i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    return btoa(s);
  }
  function fromB64(b64) {
    var s = atob(b64 || ''), u = new Uint8Array(s.length);
    for (var i = 0; i < s.length; i++) u[i] = s.charCodeAt(i);
    return new DataView(u.buffer);
  }

  class Target extends EventTarget {
    _fire(type) {
      var ev = new Event(type);
      this.dispatchEvent(ev);
      var h = this['on' + type];
      if (typeof h === 'function') h.call(this, ev);
    }
  }

  var devices = new Map();          // id -> BluetoothDevice
  var characteristics = new Map();  // "id|service|char" -> characteristic

  class BluetoothDevice extends Target {
    constructor(id, name) {
      super();
      this.id = id;
      this.name = name;
      this.gatt = new BluetoothRemoteGATTServer(this);
      this.ongattserverdisconnected = null;
      this.onadvertisementreceived = null;
      this.watchingAdvertisements = false;
    }
    watchAdvertisements() { return Promise.reject(new DOMException('watchAdvertisements is not supported.', 'NotSupportedError')); }
    forget() { this.gatt.disconnect(); devices.delete(this.id); return Promise.resolve(); }
  }

  class BluetoothRemoteGATTServer {
    constructor(device) { this.device = device; this.connected = false; this._services = new Map(); }
    _check() {
      if (!this.connected) throw new DOMException('GATT Server is disconnected. Cannot perform GATT operations. (Re)connect first with `device.gatt.connect`.', 'NetworkError');
    }
    async connect() {
      await call('connect', { id: this.device.id });
      this.connected = true;
      return this;
    }
    disconnect() {
      if (!this.connected) return;
      call('disconnect', { id: this.device.id }).catch(function () {});
    }
    async getPrimaryService(service) {
      var list = await this._list(resolveUUID('services', service));
      return list[0];
    }
    async getPrimaryServices(service) {
      return this._list(service === undefined ? undefined : resolveUUID('services', service));
    }
    async _list(uuid) {
      this._check();
      var uuids = await call('getPrimaryServices', { id: this.device.id, service: uuid });
      var self = this;
      return uuids.map(function (u) {
        var s = self._services.get(u);
        if (!s) { s = new BluetoothRemoteGATTService(self.device, u); self._services.set(u, s); }
        return s;
      });
    }
  }

  class BluetoothRemoteGATTService extends Target {
    constructor(device, uuid) { super(); this.device = device; this.uuid = uuid; this.isPrimary = true; this._chars = new Map(); }
    async getCharacteristic(c) {
      var list = await this._list(resolveUUID('characteristics', c));
      return list[0];
    }
    async getCharacteristics(c) {
      return this._list(c === undefined ? undefined : resolveUUID('characteristics', c));
    }
    getIncludedService() { return Promise.reject(new DOMException('Included services are not supported.', 'NotSupportedError')); }
    getIncludedServices() { return this.getIncludedService(); }
    async _list(uuid) {
      this.device.gatt._check();
      var items = await call('getCharacteristics', { id: this.device.id, service: this.uuid, characteristic: uuid });
      var self = this;
      return items.map(function (it) {
        var ch = self._chars.get(it.uuid);
        if (!ch) {
          ch = new BluetoothRemoteGATTCharacteristic(self, it.uuid, it.properties);
          self._chars.set(it.uuid, ch);
          characteristics.set(self.device.id + '|' + self.uuid + '|' + it.uuid, ch);
        }
        return ch;
      });
    }
  }

  class BluetoothRemoteGATTCharacteristic extends Target {
    constructor(service, uuid, properties) {
      super();
      this.service = service;
      this.uuid = uuid;
      this.properties = Object.freeze(Object.assign({}, properties));
      this.value = null;
      this.oncharacteristicvaluechanged = null;
    }
    _args(extra) {
      var a = { id: this.service.device.id, service: this.service.uuid, characteristic: this.uuid };
      for (var k in extra) a[k] = extra[k];
      return a;
    }
    async readValue() {
      this.service.device.gatt._check();
      this.value = fromB64(await call('read', this._args()));
      return this.value;
    }
    writeValue(v) { return this._write(v, 'auto'); }
    writeValueWithResponse(v) { return this._write(v, 'with'); }
    writeValueWithoutResponse(v) { return this._write(v, 'without'); }
    async _write(v, mode) {
      var b64 = toB64(toBytes(v)); // copy now, like the spec
      this.service.device.gatt._check();
      await call('write', this._args({ value: b64, mode: mode }));
    }
    async startNotifications() {
      this.service.device.gatt._check();
      await call('notify', this._args({ enable: true }));
      return this;
    }
    async stopNotifications() {
      if (this.service.device.gatt.connected) await call('notify', this._args({ enable: false }));
      return this;
    }
    getDescriptor() { return Promise.reject(new DOMException('Descriptors are not supported.', 'NotSupportedError')); }
    getDescriptors() { return this.getDescriptor(); }
  }

  class Bluetooth extends Target {
    constructor() { super(); this.onavailabilitychanged = null; }
    getAvailability() { return call('getAvailability', {}); }
    getDevices() { return Promise.resolve(Array.from(devices.values())); }
    async requestDevice(options) {
      options = options || {};
      var acceptAll = !!options.acceptAllDevices;
      var filters = options.filters;
      if (acceptAll && filters) throw new TypeError('Either \'filters\' should be present or \'acceptAllDevices\' should be true, but not both.');
      if (!acceptAll && !(filters && filters.length)) throw new TypeError('Either \'filters\' should be present or \'acceptAllDevices\' should be true.');
      var normalized = (filters || []).map(function (f) {
        var o = {};
        if (f.services) o.services = f.services.map(function (s) { return resolveUUID('services', s); });
        if (f.name !== undefined) o.name = String(f.name);
        if (f.namePrefix !== undefined) o.namePrefix = String(f.namePrefix);
        return o;
      });
      var r = await call('requestDevice', { filters: normalized, acceptAllDevices: acceptAll });
      var d = devices.get(r.id);
      if (!d) { d = new BluetoothDevice(r.id, r.name || undefined); devices.set(r.id, d); }
      else if (r.name) d.name = r.name;
      return d;
    }
  }

  var bluetooth = new Bluetooth();
  Object.defineProperty(navigator, 'bluetooth', { value: bluetooth, configurable: true, enumerable: true });
  if (!window.BluetoothUUID) {
    window.BluetoothUUID = {
      getService: function (a) { return resolveUUID('services', a); },
      getCharacteristic: function (a) { return resolveUUID('characteristics', a); },
      getDescriptor: function (a) { return resolveUUID('descriptors', a); },
      canonicalUUID: canonicalUUID,
    };
  }
  // Lets pages tell they're running inside the app, e.g. to hide "use Chrome" hints.
  window.MagicArtsApp = Object.freeze({ platform: 'ios' });

  Object.defineProperty(window, '__maBle', {
    value: Object.freeze({
      _event: function (e) {
        if (e.type === 'disconnected') {
          var d = devices.get(e.id);
          if (d) {
          d.gatt.connected = false;
          d.gatt._services.clear();
          characteristics.forEach(function (_, k) { if (k.indexOf(e.id + '|') === 0) characteristics.delete(k); });
          d._fire('gattserverdisconnected');
          }
        } else if (e.type === 'value') {
          var ch = characteristics.get(e.id + '|' + e.service + '|' + e.characteristic);
          if (ch) { ch.value = fromB64(e.value); ch._fire('characteristicvaluechanged'); }
        }
        // Native events arrive in the main page; a toy page in a frame may own the device too.
        for (var i = 0; i < window.frames.length; i++) {
          try { if (window.frames[i].__maBle) window.frames[i].__maBle._event(e); } catch (err) {}
        }
      },
    }),
  });
})();
